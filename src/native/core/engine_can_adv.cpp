// Advanced CAN/CANFD capabilities:
//   - Backend high-speed cyclic / 0 ms full-speed & batch group send scheduler
//   - Native streaming CSV/TXT real-time disk capture with optional MB splitting
//   - Passive / listen-only baudrate auto-detection (quick preset + full BRP scan)
//
// Locking rule: CanDiskLogger, CanTxScheduler and CanBaudDetector NEVER hold their own
// lock while acquiring Engine::Impl::mu, and stopping/joining threads ALWAYS runs without mu.

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/bytes.h"
#include "core/clock.h"
#include "core/engine_internal.h"
#include "core/strings.h"
#include "protocol/zqwl_canfd.h"

namespace edt::engine {
namespace {

std::optional<zqwl::TransmitMode> parseTxModeStr(std::string_view s) {
  if (s == "normal") return zqwl::TransmitMode::Normal;
  if (s == "singleShot") return zqwl::TransmitMode::SingleShot;
  if (s == "selfTest") return zqwl::TransmitMode::SelfTest;
  if (s == "singleSelfTest") return zqwl::TransmitMode::SingleSelfTest;
  return std::nullopt;
}

std::optional<ApiError> readIntField(const Json& obj, const char* key, bool required, int64_t lo,
                                     int64_t hi, std::optional<int64_t>& out,
                                     const std::string& pathPrefix = {}) {
  const std::string p = pathPrefix.empty() ? std::string(key) : pathPrefix + "." + key;
  const auto it = obj.find(key);
  if (it == obj.end()) {
    if (required) return invalidRequest(p, "缺少 " + p);
    return std::nullopt;
  }
  if (!it->is_number_integer()) return invalidRequest(p, p + " 应为整数");
  const int64_t v = it->get<int64_t>();
  if (v < lo || v > hi) {
    return invalidField(p, p + " 应在 " + std::to_string(lo) + " 到 " + std::to_string(hi) + " 之间");
  }
  out = v;
  return std::nullopt;
}

std::optional<ApiError> readBoolField(const Json& obj, const char* key, bool defVal, bool& out,
                                      const std::string& pathPrefix = {}) {
  out = defVal;
  const std::string p = pathPrefix.empty() ? std::string(key) : pathPrefix + "." + key;
  const auto it = obj.find(key);
  if (it == obj.end()) return std::nullopt;
  if (!it->is_boolean()) return invalidRequest(p, p + " 应为布尔值");
  out = it->get<bool>();
  return std::nullopt;
}

std::string formatIdHexStr(uint32_t id, bool extended) {
  char buf[16];
  if (extended)
    std::snprintf(buf, sizeof(buf), "0x%08X", id & 0x1FFFFFFFu);
  else
    std::snprintf(buf, sizeof(buf), "0x%03X", id & 0x7FFu);
  return buf;
}

std::string formatWallTimeStr(int64_t wallUs) {
  if (wallUs <= 0) wallUs = clock::wallUs();
  const time_t sec = static_cast<time_t>(wallUs / 1'000'000);
  const int ms = static_cast<int>((wallUs % 1'000'000) / 1000);
  std::tm tmLocal{};
  localtime_s(&tmLocal, &sec);
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03d", tmLocal.tm_hour, tmLocal.tm_min,
                tmLocal.tm_sec, ms < 0 ? 0 : ms);
  return buf;
}

std::string csvEscape(const std::string& s) {
  if (s.find_first_of(",\"\r\n") == std::string::npos) return s;
  std::string out = "\"";
  for (char c : s) {
    if (c == '"') out += "\"\"";
    else out += c;
  }
  out += '"';
  return out;
}

const char* protoLabel(const zqwl::CanFrame& f) {
  if (f.protocol == zqwl::Protocol::CanFd) return f.brs ? "CANFD+BRS" : "CANFD";
  return "CAN";
}

std::wstring buildPartPath(const std::wstring& basePath, uint32_t partIndex) {
  if (partIndex <= 1) return basePath;
  const size_t slash = basePath.find_last_of(L"\\/");
  const size_t dot = basePath.find_last_of(L'.');
  const bool hasExt = dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash);
  wchar_t suffix[24];
  std::swprintf(suffix, sizeof(suffix) / sizeof(suffix[0]), L"_part%03u", partIndex);
  if (!hasExt) return basePath + suffix;
  return basePath.substr(0, dot) + suffix + basePath.substr(dot);
}

bool parseSchedFrameItem(const Json& item, const std::string& path, uint8_t channelCount,
                         bool hasDelay, zqwl::CanFrame& outFrame, uint32_t& outDelayMs,
                         std::optional<ApiError>& err) {
  if (!item.is_object()) {
    err = invalidRequest(path, path + " 应为对象");
    return false;
  }
  if (hasDelay) {
    if (auto k = firstUnknown(item, {"enabled", "channelIndex", "id", "extended", "remote", "canfd",
                                     "brs", "txMode", "dlc", "dataHex", "delayMs"})) {
      err = invalidRequest(path + "." + *k, *k + "：未知字段");
      return false;
    }
  } else {
    if (auto k = firstUnknown(item, {"channelIndex", "id", "extended", "remote", "canfd", "brs",
                                     "txMode", "dlc", "dataHex"})) {
      err = invalidRequest(path + "." + *k, *k + "：未知字段");
      return false;
    }
  }

  std::optional<int64_t> chIdx, idVal, dlcVal, delayVal;
  bool extended = false, remote = false, canfd = false, brs = false;
  if (auto e = readIntField(item, "channelIndex", false, 0, static_cast<int64_t>(channelCount) - 1,
                            chIdx, path)) {
    err = e;
    return false;
  }
  if (auto e = readBoolField(item, "extended", false, extended, path)) {
    err = e;
    return false;
  }
  if (auto e = readBoolField(item, "remote", false, remote, path)) {
    err = e;
    return false;
  }
  if (auto e = readBoolField(item, "canfd", false, canfd, path)) {
    err = e;
    return false;
  }
  if (auto e = readBoolField(item, "brs", false, brs, path)) {
    err = e;
    return false;
  }
  const int64_t maxId = extended ? 0x1FFFFFFFL : 0x7FFL;
  if (auto e = readIntField(item, "id", true, 0, maxId, idVal, path)) {
    err = e;
    return false;
  }
  if (auto e = readIntField(item, "dlc", false, 0, 64, dlcVal, path)) {
    err = e;
    return false;
  }
  if (hasDelay) {
    if (auto e = readIntField(item, "delayMs", false, 0, 60000, delayVal, path)) {
      err = e;
      return false;
    }
  }

  zqwl::TransmitMode txMode = zqwl::TransmitMode::Normal;
  if (const auto it = item.find("txMode"); it != item.end()) {
    if (!it->is_string()) {
      err = invalidRequest(path + ".txMode", "txMode 应为字符串");
      return false;
    }
    const auto m = parseTxModeStr(it->get_ref<const std::string&>());
    if (!m) {
      err = invalidField(path + ".txMode", "txMode 应为 normal、singleShot、selfTest 或 singleSelfTest");
      return false;
    }
    txMode = *m;
  }

  std::string dataHex;
  if (const auto it = item.find("dataHex"); it != item.end()) {
    if (!it->is_string()) {
      err = invalidRequest(path + ".dataHex", "dataHex 应为字符串");
      return false;
    }
    dataHex = it->get_ref<const std::string&>();
  }
  std::string hexErr;
  const auto decoded = bytes::parseHex(dataHex, &hexErr);
  if (!decoded) {
    err = invalidField(path + ".dataHex", "无法按 Hex 解码：" + hexErr);
    return false;
  }
  if (remote && !decoded->empty()) {
    err = invalidField(path + ".dataHex", "远程帧不能携带数据");
    return false;
  }
  if (decoded->size() > zqwl::kMaxCanFdPayload) {
    err = invalidField(path + ".dataHex", "数据长度不能超过 64 字节");
    return false;
  }

  uint8_t dlc = 0;
  if (dlcVal) {
    dlc = static_cast<uint8_t>(*dlcVal);
  } else if (!remote) {
    dlc = canfd ? zqwl::normalizeCanFdDlc(decoded->size())
                : static_cast<uint8_t>(std::min<size_t>(decoded->size(), 8));
  }
  if (canfd && remote) {
    err = invalidField(path + ".remote", "CANFD 协议不支持远程帧");
    return false;
  }
  if (!canfd && brs) {
    err = invalidField(path + ".brs", "标准 CAN 帧不能启用 BRS 加速");
    return false;
  }
  if (canfd) {
    if (!zqwl::isValidCanFdDlc(dlc)) {
      err = invalidField(path + ".dlc", "CANFD 长度必须为 0–8、12、16、20、24、32、48 或 64");
      return false;
    }
  } else if (!zqwl::isValidCanDlc(dlc)) {
    err = invalidField(path + ".dlc", "CAN 长度必须在 0–8 之间");
    return false;
  }
  if (!remote && decoded->size() > dlc) {
    err = invalidField(path + ".dataHex", "数据字节数不能超过帧长度 DLC");
    return false;
  }

  outFrame = zqwl::CanFrame{};
  outFrame.channel = static_cast<uint8_t>(chIdx.value_or(0));
  outFrame.id = static_cast<uint32_t>(*idVal);
  outFrame.format = extended ? zqwl::FrameFormat::Extended : zqwl::FrameFormat::Standard;
  outFrame.type = remote ? zqwl::FrameType::Remote : zqwl::FrameType::Data;
  outFrame.protocol = canfd ? zqwl::Protocol::CanFd : zqwl::Protocol::Can;
  outFrame.brs = brs;
  outFrame.txMode = txMode;
  outFrame.dlc = dlc;
  if (!remote && !decoded->empty()) {
    std::copy(decoded->begin(), decoded->end(), outFrame.data.begin());
  }
  outDelayMs = static_cast<uint32_t>(delayVal.value_or(0));
  return true;
}

void incrementFrameInPlace(zqwl::CanFrame& f, bool incId, bool incData) {
  if (incId) {
    const uint32_t mask = f.format == zqwl::FrameFormat::Extended ? 0x1FFFFFFFu : 0x7FFu;
    f.id = (f.id + 1u) & mask;
  }
  if (incData && f.type == zqwl::FrameType::Data && f.dlc > 0) {
    const uint8_t limit = std::min<uint8_t>(f.dlc, 8);
    for (uint8_t i = 0; i < limit; ++i) {
      if (++f.data[i] != 0) break;
    }
  }
}

struct ScheduledItem {
  zqwl::CanFrame frame;
  uint32_t delayMs = 0;
};

struct TxTaskSpec {
  std::string mode = "single";  // "single" | "group"
  uint32_t periodMs = 100;
  int32_t repeatCount = 1;  // -1 infinite, else 1..10000000
  bool idIncrement = false;
  bool dataIncrement = false;
  std::vector<ScheduledItem> items;
};

struct DetectCandidate {
  std::string label;
  bool customBaud = false;
  bool isDataPhase = false;
  uint32_t arbBaud = 500000;
  uint32_t dataBaud = 2000000;
  project::CanBitTimingConfig arbTiming{};
  project::CanBitTimingConfig dataTiming{};
};

std::optional<project::CanBitTimingConfig> bestTimingForBrp(uint16_t brp, double targetSamplePct,
                                                            uint8_t sjw, bool isDataPhase) {
  // Prefer integer kHz baudrates and close sample-point match.
  std::optional<project::CanBitTimingConfig> best;
  double bestScore = 1e9;
  for (uint8_t t1 = 2; t1 <= 16; ++t1) {
    for (uint8_t t2 = sjw; t2 <= 8; ++t2) {
      const zqwl::BitTiming t{brp, t1, t2, sjw};
      const double b = zqwl::actualBaud(t);
      if (isDataPhase) {
        if (b < 100000.0 || b > 5500000.0) continue;
      } else {
        if (b < 5000.0 || b > 1000000.0) continue;
      }
      const double sp = zqwl::samplePointPct(t);
      const double diff = std::fabs(sp - targetSamplePct);
      if (diff < bestScore) {
        bestScore = diff;
        best = project::CanBitTimingConfig{brp, t1, t2, sjw};
      }
    }
  }
  return best;
}

}  // namespace

// ------------------------------------------------------------ CanDiskLogger ----

class CanDiskLogger {
 public:
  CanDiskLogger() = default;
  ~CanDiskLogger() { stop(nullptr); }

  bool start(const std::wstring& pathW, const std::string& format, uint32_t maxFileSizeMb,
             std::string& errorOut) {
    std::lock_guard<std::mutex> lock(mu_);
    closeUnlocked();
    basePathW_ = pathW;
    basePathUtf8_ = str::narrow(pathW);
    format_ = format == "txt" ? "txt" : "csv";
    maxFileSizeMb_ = maxFileSizeMb;
    maxFileBytes_ = static_cast<uint64_t>(maxFileSizeMb) * 1024ULL * 1024ULL;
    savedFrames_ = 0;
    savedBytes_ = 0;
    currentFileBytes_ = 0;
    partIndex_ = 1;
    framesSinceFlush_ = 0;
    lastError_.clear();

    if (!openPartUnlocked(1, errorOut)) {
      active_ = false;
      lastError_ = errorOut;
      return false;
    }
    active_ = true;
    return true;
  }

  void writeFrame(const hal::CanFrameEvent& ev) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!active_ || file_ == INVALID_HANDLE_VALUE) return;

    const uint64_t seq = savedFrames_ + 1;
    const std::string tStr = formatWallTimeStr(ev.wallUs);
    const char* dir = ev.isTx ? "TX" : "RX";
    const std::string chStr = "CAN" + std::to_string(ev.frame.channel);
    const std::string idStr =
        formatIdHexStr(ev.frame.id, ev.frame.format == zqwl::FrameFormat::Extended);
    const char* fType = ev.frame.type == zqwl::FrameType::Remote ? "远程帧" : "数据帧";
    const char* fFmt = ev.frame.format == zqwl::FrameFormat::Extended ? "扩展帧" : "标准帧";
    const char* pLbl = protoLabel(ev.frame);
    const size_t dataLen = ev.frame.type == zqwl::FrameType::Remote ? 0 : ev.frame.dlc;
    const std::string dataHex =
        ev.frame.type == zqwl::FrameType::Remote ? "—"
        : (dataLen > 0 ? bytes::toHex(ev.frame.data.data(), dataLen) : std::string());

    std::string line;
    if (format_ == "csv") {
      line.reserve(128 + dataHex.size());
      line += std::to_string(seq) + "," + csvEscape(tStr) + "," + dir + "," + chStr + "," + idStr +
              "," + fType + "," + fFmt + "," + pLbl + "," + std::to_string(ev.frame.dlc) + "," +
              csvEscape(dataHex) + "\r\n";
    } else {
      char head[128];
      std::snprintf(head, sizeof(head), "%-8llu %-12s %-3s %-5s %-11s %-8s %-8s %-10s %-4u ",
                    static_cast<unsigned long long>(seq), tStr.c_str(), dir, chStr.c_str(),
                    idStr.c_str(), fType, fFmt, pLbl, static_cast<unsigned>(ev.frame.dlc));
      line = head + dataHex + "\r\n";
    }

    if (maxFileBytes_ > 0 && currentFileBytes_ > 0 &&
        currentFileBytes_ + line.size() > maxFileBytes_) {
      closeUnlocked();
      std::string err;
      if (!openPartUnlocked(partIndex_ + 1, err)) {
        active_ = false;
        lastError_ = err;
        return;
      }
      ++partIndex_;
    }

    if (!writeRawUnlocked(line.data(), line.size(), lastError_)) {
      active_ = false;
      closeUnlocked();
      return;
    }
    ++savedFrames_;
    if (++framesSinceFlush_ >= 64) {
      FlushFileBuffers(file_);
      framesSinceFlush_ = 0;
    }
  }

  Json stop(Json* finalStatus = nullptr) {
    std::lock_guard<std::mutex> lock(mu_);
    closeUnlocked();
    active_ = false;
    Json j = statusLocked();
    if (finalStatus) *finalStatus = j;
    return j;
  }

  Json statusJson() const {
    std::lock_guard<std::mutex> lock(mu_);
    return statusLocked();
  }

  bool isActive() const {
    std::lock_guard<std::mutex> lock(mu_);
    return active_;
  }

 private:
  bool writeRawUnlocked(const char* data, size_t len, std::string& errOut) {
    size_t off = 0;
    while (off < len) {
      DWORD written = 0;
      const DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - off, 64 * 1024));
      if (!WriteFile(file_, data + off, chunk, &written, nullptr) || written == 0) {
        errOut = "写入日志文件失败：" + str::systemMessage(GetLastError());
        return false;
      }
      off += written;
      savedBytes_ += written;
      currentFileBytes_ += written;
    }
    return true;
  }

  bool openPartUnlocked(uint32_t part, std::string& errOut) {
    const std::wstring target = buildPartPath(basePathW_, part);
    HANDLE h = CreateFileW(target.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
      errOut = "无法创建日志文件：" + str::systemMessage(GetLastError());
      return false;
    }
    file_ = h;
    currentFileBytes_ = 0;
    static const char kCsvHeader[] =
        "\xEF\xBB\xBF序号,时间,方向,通道,帧ID,帧类型,帧格式,协议类型,长度,数据(HEX)\r\n";
    static const char kTxtHeader[] =
        "序号     时间         方向 通道 帧ID       帧类型   帧格式   协议类型   长度 数据(HEX)\r\n";
    const char* hdr = format_ == "csv" ? kCsvHeader : kTxtHeader;
    const size_t hdrLen = format_ == "csv" ? (sizeof(kCsvHeader) - 1) : (sizeof(kTxtHeader) - 1);
    if (!writeRawUnlocked(hdr, hdrLen, errOut)) {
      closeUnlocked();
      return false;
    }
    return true;
  }

  void closeUnlocked() {
    if (file_ != INVALID_HANDLE_VALUE) {
      FlushFileBuffers(file_);
      CloseHandle(file_);
      file_ = INVALID_HANDLE_VALUE;
    }
  }

  Json statusLocked() const {
    Json j = Json::object();
    j["active"] = active_;
    j["path"] = basePathUtf8_;
    j["format"] = format_;
    j["maxFileSizeMb"] = maxFileSizeMb_;
    j["savedFrames"] = std::to_string(savedFrames_);
    j["savedBytes"] = std::to_string(savedBytes_);
    j["fileCount"] = active_ || savedFrames_ > 0 ? partIndex_ : 0;
    j["lastError"] = lastError_.empty() ? Json(nullptr) : Json(lastError_);
    return j;
  }

  mutable std::mutex mu_;
  bool active_ = false;
  HANDLE file_ = INVALID_HANDLE_VALUE;
  std::wstring basePathW_;
  std::string basePathUtf8_;
  std::string format_ = "csv";
  uint32_t maxFileSizeMb_ = 0;
  uint64_t maxFileBytes_ = 0;
  uint64_t savedFrames_ = 0;
  uint64_t savedBytes_ = 0;
  uint64_t currentFileBytes_ = 0;
  uint32_t partIndex_ = 1;
  uint32_t framesSinceFlush_ = 0;
  std::string lastError_;
};

// ------------------------------------------------------------ CanTxScheduler ----

class CanTxScheduler {
 public:
  CanTxScheduler(Engine::Impl& d, std::string channelId, uint64_t generation, hal::CanTransport* ct,
                 std::shared_ptr<CanDiskLogger> logger, TxTaskSpec spec)
      : d_(d),
        channelId_(std::move(channelId)),
        generation_(generation),
        ct_(ct),
        logger_(std::move(logger)),
        spec_(std::move(spec)) {}

  ~CanTxScheduler() { stopAndJoin(); }

  void start() {
    std::lock_guard<std::mutex> life(lifecycleMu_);
    if (stop_.load()) return;
    {
      std::lock_guard<std::mutex> lock(mu_);
      running_ = true;
    }
    emitStatus();
    thread_ = std::thread([this] { run(); });
  }

  void signalStop() {
    stop_.store(true);
    {
      std::lock_guard<std::mutex> lock(mu_);
      cv_.notify_all();
    }
  }

  void stopAndJoin() {
    signalStop();
    std::lock_guard<std::mutex> life(lifecycleMu_);
    if (thread_.joinable()) {
      if (thread_.get_id() == std::this_thread::get_id()) thread_.detach();
      else thread_.join();
    }
  }

  bool isRunning() const {
    std::lock_guard<std::mutex> lock(mu_);
    return running_;
  }

  Json statusJson() const {
    std::lock_guard<std::mutex> lock(mu_);
    return statusLocked();
  }

 private:
  Json statusLocked() const {
    Json j = Json::object();
    j["channelId"] = channelId_;
    j["running"] = running_;
    j["mode"] = spec_.mode;
    j["sentFrames"] = std::to_string(sentFrames_);
    j["roundsCompleted"] = std::to_string(rounds_);
    j["failedFrames"] = std::to_string(failedFrames_);
    j["lastError"] = lastError_.empty() ? Json(nullptr) : Json(lastError_);
    return j;
  }

  void emitStatus() {
    Json ev = statusJson();
    std::lock_guard<std::mutex> lock(d_.mu);
    ChannelRuntime* rt = d_.runtime(channelId_);
    if (!rt || !rt->inst || rt->inst->generation != generation_) return;
    d_.emit("can.txTask", std::move(ev));
  }

  bool waitMs(uint32_t ms) {
    if (ms == 0) return !stop_.load();
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait_for(lock, std::chrono::milliseconds(ms), [&] { return stop_.load(); });
    return !stop_.load();
  }

  void recordAndEmitTx(const zqwl::CanFrame& frame, int64_t nowMono, int64_t& lastEmitMono,
                       uint64_t frameNum) {
    hal::CanFrameEvent ev;
    ev.frame = frame;
    ev.isTx = true;
    ev.echoed = false;
    ev.wallUs = clock::wallUs();
    if (logger_) logger_->writeFrame(ev);

    const bool fullSpeed = spec_.periodMs == 0;
    const bool emitUiFrame = !fullSpeed || frameNum <= 20 || (nowMono - lastEmitMono) >= 5000;
    if (emitUiFrame) lastEmitMono = nowMono;

    const size_t wireBytes = frame.type == zqwl::FrameType::Remote ? 0 : frame.dlc;
    std::lock_guard<std::mutex> lock(d_.mu);
    ChannelRuntime* rt = d_.runtime(channelId_);
    if (!rt || !rt->inst || rt->inst->generation != generation_ || rt->state != ChState::Running) {
      stop_.store(true);
      return;
    }
    rt->txBytes += wireBytes;
    ++rt->txEvents;
    if (emitUiFrame) d_.emitCanFrameEvent(*rt, ev, std::string());
  }

  void run() {
    std::vector<ScheduledItem> work = spec_.items;
    int64_t lastUiStatusMono = clock::monotonicUs();
    int64_t lastFrameEmitMono = 0;
    uint64_t rounds = 0;

    while (!stop_.load()) {
      for (size_t idx = 0; idx < work.size() && !stop_.load(); ++idx) {
        if (spec_.mode == "group" && idx > 0 && !waitMs(work[idx - 1].delayMs)) break;

        if (auto err = ct_->sendCanFrame(work[idx].frame)) {
          std::lock_guard<std::mutex> lock(mu_);
          ++failedFrames_;
          lastError_ = err->message;
          stop_.store(true);
          break;
        }

        uint64_t totalSent = 0;
        {
          std::lock_guard<std::mutex> lock(mu_);
          totalSent = ++sentFrames_;
        }
        const int64_t nowMono = clock::monotonicUs();
        recordAndEmitTx(work[idx].frame, nowMono, lastFrameEmitMono, totalSent);

        if (nowMono - lastUiStatusMono >= 200'000) {
          lastUiStatusMono = nowMono;
          emitStatus();
        }
      }

      if (stop_.load()) break;

      {
        std::lock_guard<std::mutex> lock(mu_);
        rounds = ++rounds_;
      }
      if (spec_.repeatCount > 0 && rounds >= static_cast<uint64_t>(spec_.repeatCount)) break;

      if (spec_.idIncrement || spec_.dataIncrement) {
        for (auto& it : work) {
          incrementFrameInPlace(it.frame, spec_.idIncrement, spec_.dataIncrement);
        }
      }

      if (spec_.mode == "group" && !work.empty() && work.back().delayMs > 0) {
        if (!waitMs(work.back().delayMs)) break;
      }
      if (!waitMs(spec_.periodMs)) break;
    }

    {
      std::lock_guard<std::mutex> lock(mu_);
      running_ = false;
    }
    emitStatus();
  }

  Engine::Impl& d_;
  std::string channelId_;
  uint64_t generation_;
  hal::CanTransport* ct_;
  std::shared_ptr<CanDiskLogger> logger_;
  TxTaskSpec spec_;

  mutable std::mutex mu_;
  std::mutex lifecycleMu_;
  std::condition_variable cv_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
  bool running_ = false;
  uint64_t sentFrames_ = 0;
  uint64_t rounds_ = 0;
  uint64_t failedFrames_ = 0;
  std::string lastError_;
};

// ------------------------------------------------------------ CanBaudDetector ----

struct BaudDetectSpec {
  uint8_t subChannel = 0;
  std::string mode = "quick";  // "quick" | "full"
  bool detectCanFd = true;
  uint32_t dwellMs = 350;
  uint16_t brpMin = 1;
  uint16_t brpMax = 64;
  double samplePointPct = 75.0;
  uint8_t sjw = 1;
  project::CanSubChannelConfig restoreCfg;
  std::string driverMode = "native";
  bool supportsCanFd = true;
};

class CanBaudDetector {
 public:
  CanBaudDetector(Engine::Impl& d, std::string channelId, uint64_t generation,
                  hal::CanTransport* ct, std::atomic<uint64_t>* rxCounter, BaudDetectSpec spec)
      : d_(d),
        channelId_(std::move(channelId)),
        generation_(generation),
        ct_(ct),
        rxCounter_(rxCounter),
        spec_(std::move(spec)) {}

  ~CanBaudDetector() { stopAndJoin(); }

  void start() {
    std::lock_guard<std::mutex> life(lifecycleMu_);
    if (stop_.load()) return;
    {
      std::lock_guard<std::mutex> lock(mu_);
      running_ = true;
      phase_ = "arb";
      done_ = false;
      cancelled_ = false;
    }
    emitStatus();
    thread_ = std::thread([this] { run(); });
  }

  void signalStop() {
    stop_.store(true);
    {
      std::lock_guard<std::mutex> lock(mu_);
      cv_.notify_all();
    }
  }

  void stopAndJoin() {
    signalStop();
    std::lock_guard<std::mutex> life(lifecycleMu_);
    if (thread_.joinable()) {
      if (thread_.get_id() == std::this_thread::get_id()) thread_.detach();
      else thread_.join();
    }
  }

  bool isRunning() const {
    std::lock_guard<std::mutex> lock(mu_);
    return running_;
  }

  Json statusJson() const {
    std::lock_guard<std::mutex> lock(mu_);
    return statusLocked();
  }

 private:
  Json statusLocked() const {
    Json j = Json::object();
    j["channelId"] = channelId_;
    j["subChannel"] = spec_.subChannel;
    j["running"] = running_;
    j["phase"] = phase_;
    j["currentIndex"] = currentIndex_;
    j["totalSteps"] = totalSteps_;
    j["currentLabel"] = currentLabel_;
    j["matched"] = !matches_.empty();
    j["matches"] = matches_;
    j["done"] = done_;
    j["cancelled"] = cancelled_;
    j["error"] = error_.empty() ? Json(nullptr) : Json(error_);
    return j;
  }

  void emitStatus() {
    Json ev = statusJson();
    std::lock_guard<std::mutex> lock(d_.mu);
    ChannelRuntime* rt = d_.runtime(channelId_);
    if (!rt || !rt->inst || rt->inst->generation != generation_) return;
    d_.emit("can.detect", std::move(ev));
  }

  bool waitForRxOrStop(uint64_t baselineCount, uint32_t dwellMs) {
    const int64_t deadline = clock::monotonicUs() + static_cast<int64_t>(dwellMs) * 1000;
    while (!stop_.load()) {
      if (rxCounter_->load(std::memory_order_relaxed) > baselineCount) return true;
      const int64_t now = clock::monotonicUs();
      if (now >= deadline) break;
      const int64_t remMs = std::min<int64_t>(20, (deadline - now + 999) / 1000);
      std::unique_lock<std::mutex> lock(mu_);
      cv_.wait_for(lock, std::chrono::milliseconds(std::max<int64_t>(remMs, 1)),
                   [&] { return stop_.load(); });
    }
    return !stop_.load() && rxCounter_->load(std::memory_order_relaxed) > baselineCount;
  }

  std::vector<DetectCandidate> buildArbCandidates() const {
    std::vector<DetectCandidate> list;
    if (spec_.mode == "quick") {
      for (uint32_t b : zqwl::presetArbBauds()) {
        DetectCandidate c;
        c.label = b >= 1000000 ? std::to_string(b / 1000000) + " Mbps"
                               : std::to_string(b / 1000) + " kbps";
        c.customBaud = false;
        c.arbBaud = b;
        c.dataBaud = std::max(b, std::min<uint32_t>(b * 4, 5000000));
        if (!zqwl::dataBaudToCode(c.dataBaud)) c.dataBaud = 2000000;
        list.push_back(std::move(c));
      }
      return list;
    }

    // Full scan: iterate brpMin..brpMax picking best sample-point match, dedup by effective baud.
    std::set<int64_t> seenBaud;
    for (uint16_t brp = spec_.brpMin; brp <= spec_.brpMax && list.size() < 256; ++brp) {
      const auto timing = bestTimingForBrp(brp, spec_.samplePointPct, spec_.sjw, false);
      if (!timing) continue;
      const zqwl::BitTiming t{timing->brp, timing->tseg1, timing->tseg2, timing->sjw};
      const double b = zqwl::actualBaud(t);
      const int64_t key = static_cast<int64_t>(std::llround(b));
      if (!seenBaud.insert(key).second) continue;
      DetectCandidate c;
      char buf[64];
      std::snprintf(buf, sizeof(buf), "%.0f bps (BRP %u)", b, brp);
      c.label = buf;
      c.customBaud = true;
      c.arbBaud = static_cast<uint32_t>(std::clamp<int64_t>(key, 1000, 1000000));
      c.arbTiming = *timing;
      c.dataTiming = project::CanBitTimingConfig{1, 8, 3, 1};
      list.push_back(std::move(c));
    }
    return list;
  }

  std::vector<DetectCandidate> buildDataCandidates(const DetectCandidate& arbMatch) const {
    std::vector<DetectCandidate> list;
    if (spec_.mode == "quick") {
      for (uint32_t db : zqwl::presetDataBauds()) {
        if (db < arbMatch.arbBaud) continue;
        DetectCandidate c = arbMatch;
        c.isDataPhase = true;
        c.dataBaud = db;
        c.label = (arbMatch.arbBaud >= 1000000 ? std::to_string(arbMatch.arbBaud / 1000000) + "M"
                                               : std::to_string(arbMatch.arbBaud / 1000) + "k") +
                  " / " +
                  (db >= 1000000 ? std::to_string(db / 1000000) + "M"
                                 : std::to_string(db / 1000) + "k");
        list.push_back(std::move(c));
      }
      return list;
    }
    std::set<int64_t> seenBaud;
    const uint16_t hiBrp = std::min<uint16_t>(spec_.brpMax, 32);
    for (uint16_t brp = spec_.brpMin; brp <= hiBrp && list.size() < 128; ++brp) {
      const auto timing = bestTimingForBrp(brp, spec_.samplePointPct, spec_.sjw, true);
      if (!timing) continue;
      const zqwl::BitTiming t{timing->brp, timing->tseg1, timing->tseg2, timing->sjw};
      const double b = zqwl::actualBaud(t);
      const int64_t key = static_cast<int64_t>(std::llround(b));
      if (key < static_cast<int64_t>(arbMatch.arbBaud) || !seenBaud.insert(key).second) continue;
      DetectCandidate c = arbMatch;
      c.isDataPhase = true;
      c.customBaud = true;
      c.dataBaud = static_cast<uint32_t>(std::clamp<int64_t>(key, 100000, 8000000));
      c.dataTiming = *timing;
      char buf[64];
      std::snprintf(buf, sizeof(buf), "数据 %.0f bps (BRP %u)", b, brp);
      c.label = buf;
      list.push_back(std::move(c));
    }
    return list;
  }

  Json makeMatchJson(const DetectCandidate& c, bool hasData) const {
    Json m = Json::object();
    m["label"] = c.label;
    m["protocol"] = (spec_.detectCanFd && spec_.supportsCanFd) ? "canfd" : "can";
    m["arbBaud"] = c.arbBaud;
    m["dataBaud"] = hasData ? c.dataBaud : c.arbBaud;
    m["customBaud"] = c.customBaud;
    if (c.customBaud) {
      m["arbTiming"] = {{"brp", c.arbTiming.brp},
                        {"tseg1", c.arbTiming.tseg1},
                        {"tseg2", c.arbTiming.tseg2},
                        {"sjw", c.arbTiming.sjw}};
      if (hasData) {
        m["dataTiming"] = {{"brp", c.dataTiming.brp},
                           {"tseg1", c.dataTiming.tseg1},
                           {"tseg2", c.dataTiming.tseg2},
                           {"sjw", c.dataTiming.sjw}};
      }
    }
    return m;
  }

  void run() {
    const auto arbList = buildArbCandidates();
    if (arbList.empty()) {
      {
        std::lock_guard<std::mutex> lock(mu_);
        running_ = false;
        done_ = true;
        error_ = "当前扫描区间未生成有效的位定时候选参数";
      }
      emitStatus();
      return;
    }

    std::optional<DetectCandidate> matchedArb;
    {
      std::lock_guard<std::mutex> lock(mu_);
      phase_ = "arb";
      totalSteps_ = static_cast<uint32_t>(arbList.size());
      currentIndex_ = 0;
    }

    for (size_t i = 0; i < arbList.size() && !stop_.load(); ++i) {
      const auto& c = arbList[i];
      {
        std::lock_guard<std::mutex> lock(mu_);
        currentIndex_ = static_cast<uint32_t>(i + 1);
        currentLabel_ = c.label;
      }
      emitStatus();

      project::CanSubChannelConfig probe = spec_.restoreCfg;
      probe.enabled = true;
      probe.protocol = (spec_.detectCanFd && spec_.supportsCanFd) ? "canfd" : "can";
      probe.canfdStandard = "iso";
      probe.workMode = spec_.driverMode == "zlgcan" ? "listenOnly" : "normal";
      probe.filterEnabled = false;
      probe.filters.clear();
      probe.customBaud = c.customBaud;
      probe.arbBaud = c.arbBaud;
      probe.dataBaud = c.dataBaud;
      probe.arbTiming = c.arbTiming;
      probe.dataTiming = c.dataTiming;
      if (c.customBaud) {
        const zqwl::BitTiming at{c.arbTiming.brp, c.arbTiming.tseg1, c.arbTiming.tseg2,
                                 c.arbTiming.sjw};
        const zqwl::BitTiming dt{c.dataTiming.brp, c.dataTiming.tseg1, c.dataTiming.tseg2,
                                 c.dataTiming.sjw};
        probe.customBaudString = zqwl::formatZlgCustomBaudString(at, dt);
      } else {
        probe.customBaudString.clear();
      }

      const uint64_t baseCount = rxCounter_->load(std::memory_order_relaxed);
      if (auto err = ct_->configureSubChannel(spec_.subChannel, probe, false)) {
        std::lock_guard<std::mutex> lock(mu_);
        error_ = err->message;
        break;
      }
      if (waitForRxOrStop(baseCount, spec_.dwellMs)) {
        matchedArb = c;
        std::lock_guard<std::mutex> lock(mu_);
        matches_.push_back(makeMatchJson(c, spec_.detectCanFd && spec_.supportsCanFd));
        break;
      }
    }

    if (matchedArb && !stop_.load() && spec_.detectCanFd && spec_.supportsCanFd) {
      const auto dataList = buildDataCandidates(*matchedArb);
      if (!dataList.empty()) {
        std::lock_guard<std::mutex> lock(mu_);
        phase_ = "data";
        totalSteps_ = static_cast<uint32_t>(dataList.size());
        currentIndex_ = 0;
      }
      for (size_t i = 0; i < dataList.size() && !stop_.load(); ++i) {
        const auto& c = dataList[i];
        {
          std::lock_guard<std::mutex> lock(mu_);
          currentIndex_ = static_cast<uint32_t>(i + 1);
          currentLabel_ = c.label;
        }
        emitStatus();

        project::CanSubChannelConfig probe = spec_.restoreCfg;
        probe.enabled = true;
        probe.protocol = "canfd";
        probe.canfdStandard = "iso";
        probe.workMode = spec_.driverMode == "zlgcan" ? "listenOnly" : "normal";
        probe.filterEnabled = false;
        probe.filters.clear();
        probe.customBaud = c.customBaud;
        probe.arbBaud = c.arbBaud;
        probe.dataBaud = c.dataBaud;
        probe.arbTiming = c.arbTiming;
        probe.dataTiming = c.dataTiming;
        if (c.customBaud) {
          const zqwl::BitTiming at{c.arbTiming.brp, c.arbTiming.tseg1, c.arbTiming.tseg2,
                                   c.arbTiming.sjw};
          const zqwl::BitTiming dt{c.dataTiming.brp, c.dataTiming.tseg1, c.dataTiming.tseg2,
                                   c.dataTiming.sjw};
          probe.customBaudString = zqwl::formatZlgCustomBaudString(at, dt);
        }

        const uint64_t baseCount = rxCounter_->load(std::memory_order_relaxed);
        if (ct_->configureSubChannel(spec_.subChannel, probe, false)) continue;
        if (waitForRxOrStop(baseCount, spec_.dwellMs)) {
          std::lock_guard<std::mutex> lock(mu_);
          matches_.clear();
          matches_.push_back(makeMatchJson(c, true));
          break;
        }
      }
    }

    // Restore original subchannel configuration if the device is not shutting down.
    if (!stop_.load()) {
      (void)ct_->configureSubChannel(spec_.subChannel, spec_.restoreCfg, false);
    }

    {
      std::lock_guard<std::mutex> lock(mu_);
      running_ = false;
      done_ = !stop_.load();
      cancelled_ = stop_.load();
      phase_ = "done";
    }
    emitStatus();
  }

  Engine::Impl& d_;
  std::string channelId_;
  uint64_t generation_;
  hal::CanTransport* ct_;
  std::atomic<uint64_t>* rxCounter_;
  BaudDetectSpec spec_;

  mutable std::mutex mu_;
  std::mutex lifecycleMu_;
  std::condition_variable cv_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
  bool running_ = false;
  std::string phase_ = "idle";
  uint32_t currentIndex_ = 0;
  uint32_t totalSteps_ = 0;
  std::string currentLabel_;
  Json matches_ = Json::array();
  bool done_ = false;
  bool cancelled_ = false;
  std::string error_;
};

// ------------------------------------------------------------ Lifecycle Helpers ----

void signalCanBackgroundStop(Instance& inst) {
  if (inst.can.txScheduler) inst.can.txScheduler->signalStop();
  if (inst.can.baudDetector) inst.can.baudDetector->signalStop();
}

void stopCanBackgroundTasksUnlocked(Instance& inst) {
  std::shared_ptr<CanTxScheduler> sched = std::move(inst.can.txScheduler);
  std::shared_ptr<CanBaudDetector> det = std::move(inst.can.baudDetector);
  std::shared_ptr<CanDiskLogger> logger = std::move(inst.can.logger);
  if (sched) sched->stopAndJoin();
  if (det) det->stopAndJoin();
  if (logger) (void)logger->stop();
}

void Engine::Impl::logCanFrameIfCapturing(Instance& inst, const hal::CanFrameEvent& ev) {
  if (inst.can.logger) inst.can.logger->writeFrame(ev);
}

Json Engine::Impl::canTxTaskJson(const Instance& inst) const {
  if (inst.can.txScheduler) return inst.can.txScheduler->statusJson();
  Json j = Json::object();
  j["running"] = false;
  j["mode"] = "single";
  j["sentFrames"] = "0";
  j["roundsCompleted"] = "0";
  j["failedFrames"] = "0";
  j["lastError"] = nullptr;
  return j;
}

Json Engine::Impl::canCaptureJson(const Instance& inst) const {
  if (inst.can.logger) return inst.can.logger->statusJson();
  Json j = Json::object();
  j["active"] = false;
  j["path"] = "";
  j["format"] = "csv";
  j["maxFileSizeMb"] = 0;
  j["savedFrames"] = "0";
  j["savedBytes"] = "0";
  j["fileCount"] = 0;
  j["lastError"] = nullptr;
  return j;
}

Json Engine::Impl::canDetectJson(const Instance& inst) const {
  if (inst.can.baudDetector) return inst.can.baudDetector->statusJson();
  Json j = Json::object();
  j["running"] = false;
  j["phase"] = "idle";
  j["currentIndex"] = 0;
  j["totalSteps"] = 0;
  j["currentLabel"] = "";
  j["matched"] = false;
  j["matches"] = Json::array();
  j["done"] = false;
  j["cancelled"] = false;
  j["error"] = nullptr;
  return j;
}

// ------------------------------------------------------------ Engine API ----

ApiResult Engine::canStartTxTask(const std::string& channelId, const Json& body) {
  Impl& d = *impl_;
  if (!body.is_object()) return toResult(invalidRequest("", "请求体应为 JSON 对象"));
  if (auto k = firstUnknown(body, {"mode", "periodMs", "repeatCount", "idIncrement", "dataIncrement",
                                   "frame", "items"})) {
    return toResult(invalidRequest(*k, *k + "：未知字段"));
  }
  std::string mode = "single";
  if (const auto it = body.find("mode"); it != body.end()) {
    if (!it->is_string()) return toResult(invalidRequest("mode", "mode 应为字符串"));
    mode = it->get<std::string>();
    if (mode != "single" && mode != "group")
      return toResult(invalidField("mode", "mode 应为 single 或 group"));
  }
  std::optional<int64_t> periodVal, repeatVal;
  if (auto e = readIntField(body, "periodMs", false, 0, 3600000, periodVal)) return toResult(*e);
  if (auto e = readIntField(body, "repeatCount", false, -1, 10000000, repeatVal))
    return toResult(*e);
  if (repeatVal && *repeatVal == 0) {
    return toResult(invalidField("repeatCount", "发送次数须为 -1（持续）或 1 到 10000000"));
  }
  bool idInc = false, dataInc = false;
  if (auto e = readBoolField(body, "idIncrement", false, idInc)) return toResult(*e);
  if (auto e = readBoolField(body, "dataIncrement", false, dataInc)) return toResult(*e);

  uint8_t channelCount = 1;
  {
    std::lock_guard<std::mutex> lock(d.mu);
    if (d.shuttingDown) return toResult(shuttingDownError());
    const ChannelRuntime* rt = d.runtime(channelId);
    const project::Channel* ch = d.project.findChannel(channelId);
    if (!rt || !ch) return toResult(notFound("通道不存在"));
    if (ch->type() != project::ChannelType::CanFd) {
      return toResult(makeError(501, "unsupported", "只有 CAN/CANFD 通道支持发送任务", {}, channelId));
    }
    channelCount = std::get<project::CanFdSettings>(ch->settings).channelCount;
  }

  TxTaskSpec spec;
  spec.mode = mode;
  spec.periodMs = static_cast<uint32_t>(periodVal.value_or(mode == "group" ? 1000 : 100));
  spec.repeatCount = static_cast<int32_t>(repeatVal.value_or(1));
  spec.idIncrement = idInc;
  spec.dataIncrement = dataInc;

  if (mode == "single") {
    const auto fIt = body.find("frame");
    if (fIt == body.end()) return toResult(invalidRequest("frame", "缺少 frame"));
    ScheduledItem item;
    std::optional<ApiError> err;
    if (!parseSchedFrameItem(*fIt, "frame", channelCount, false, item.frame, item.delayMs, err)) {
      return toResult(*err);
    }
    spec.items.push_back(std::move(item));
  } else {
    const auto it = body.find("items");
    if (it == body.end()) return toResult(invalidRequest("items", "缺少 items"));
    if (!it->is_array()) return toResult(invalidRequest("items", "items 应为数组"));
    if (it->empty() || it->size() > 200) {
      return toResult(invalidField("items", "分组条目数须在 1 到 200 之间"));
    }
    for (size_t i = 0; i < it->size(); ++i) {
      const Json& row = (*it)[i];
      const std::string p = "items[" + std::to_string(i) + "]";
      bool rowEn = true;
      if (row.is_object()) {
        if (auto e = readBoolField(row, "enabled", true, rowEn, p)) return toResult(*e);
      }
      ScheduledItem item;
      std::optional<ApiError> err;
      if (!parseSchedFrameItem(row, p, channelCount, true, item.frame, item.delayMs, err)) {
        return toResult(*err);
      }
      if (rowEn) spec.items.push_back(std::move(item));
    }
    if (spec.items.empty()) {
      return toResult(invalidField("items", "请至少勾选 1 条待发送帧"));
    }
  }

  std::shared_ptr<CanTxScheduler> prevFinished;
  std::shared_ptr<CanTxScheduler> created;
  {
    std::lock_guard<std::mutex> lock(d.mu);
    if (d.shuttingDown) return toResult(shuttingDownError());
    ChannelRuntime* rt = d.runtime(channelId);
    const project::Channel* ch = d.project.findChannel(channelId);
    if (!rt || !ch) return toResult(notFound("通道不存在"));
    if (rt->state != ChState::Running || !rt->inst || !rt->inst->transport) {
      return toResult(invalidState(*rt, "通道未运行，不能启动发送任务"));
    }
    if (rt->inst->can.baudDetector && rt->inst->can.baudDetector->isRunning()) {
      return toResult(busyError("正在执行波特率自动识别，请先停止后再发送", channelId));
    }
    if (rt->inst->can.txScheduler && rt->inst->can.txScheduler->isRunning()) {
      return toResult(busyError("已有周期或分组发送任务正在运行，请先停止", channelId));
    }
    hal::CanTransport* ct = rt->inst->transport->asCanTransport();
    if (!ct) return toResult(makeError(501, "unsupported", "通道传输不支持 CAN", {}, channelId));

    prevFinished = std::move(rt->inst->can.txScheduler);
    if (!rt->inst->can.logger) rt->inst->can.logger = std::make_shared<CanDiskLogger>();
    created = std::make_shared<CanTxScheduler>(d, channelId, rt->inst->generation, ct,
                                               rt->inst->can.logger, std::move(spec));
    rt->inst->can.txScheduler = created;
  }
  prevFinished.reset();  // join finished prior scheduler outside lock
  created->start();
  return okResult(Json{{"txTask", created->statusJson()}});
}

ApiResult Engine::canStopTxTask(const std::string& channelId) {
  Impl& d = *impl_;
  std::shared_ptr<CanTxScheduler> sched;
  {
    std::lock_guard<std::mutex> lock(d.mu);
    if (d.shuttingDown) return toResult(shuttingDownError());
    ChannelRuntime* rt = d.runtime(channelId);
    const project::Channel* ch = d.project.findChannel(channelId);
    if (!rt || !ch) return toResult(notFound("通道不存在"));
    if (ch->type() != project::ChannelType::CanFd) {
      return toResult(makeError(501, "unsupported", "只有 CAN/CANFD 通道支持发送任务", {}, channelId));
    }
    if (!rt->inst || !rt->inst->can.txScheduler) {
      return okResult(Json{{"txTask", Json{{"running", false}}}});
    }
    sched = rt->inst->can.txScheduler;
    sched->signalStop();
  }
  sched->stopAndJoin();
  return okResult(Json{{"txTask", sched->statusJson()}});
}

ApiResult Engine::canStartCapture(const std::string& channelId, const Json& body) {
  Impl& d = *impl_;
  if (!body.is_object()) return toResult(invalidRequest("", "请求体应为 JSON 对象"));
  if (auto k = firstUnknown(body, {"format", "maxFileSizeMb", "path"})) {
    return toResult(invalidRequest(*k, *k + "：未知字段"));
  }
  std::string format = "csv";
  if (const auto it = body.find("format"); it != body.end()) {
    if (!it->is_string()) return toResult(invalidRequest("format", "format 应为字符串"));
    format = it->get<std::string>();
    if (format != "csv" && format != "txt") {
      return toResult(invalidField("format", "format 应为 csv 或 txt"));
    }
  }
  std::optional<int64_t> maxMb;
  if (auto e = readIntField(body, "maxFileSizeMb", false, 0, 1024, maxMb)) return toResult(*e);

  std::optional<std::string> explicitPath;
  if (const auto it = body.find("path"); it != body.end()) {
    if (!it->is_string()) return toResult(invalidRequest("path", "path 应为字符串"));
    const std::string& p = it->get_ref<const std::string&>();
    if (p.empty()) return toResult(invalidField("path", "保存路径不能为空"));
    explicitPath = p;
  }

  std::shared_ptr<PathPicker> picker;
  std::string chName = "can";
  {
    std::lock_guard<std::mutex> lock(d.mu);
    if (d.shuttingDown) return toResult(shuttingDownError());
    ChannelRuntime* rt = d.runtime(channelId);
    const project::Channel* ch = d.project.findChannel(channelId);
    if (!rt || !ch) return toResult(notFound("通道不存在"));
    if (ch->type() != project::ChannelType::CanFd) {
      return toResult(makeError(501, "unsupported", "只有 CAN/CANFD 通道支持实时存盘", {}, channelId));
    }
    if (rt->state != ChState::Running || !rt->inst) {
      return toResult(invalidState(*rt, "通道未运行，不能启动实时存盘"));
    }
    if (rt->inst->can.logger && rt->inst->can.logger->isActive()) {
      return toResult(busyError("实时存盘已在运行中，请先停止", channelId));
    }
    picker = d.opt.picker;
    if (!ch->displayName.empty()) chName = ch->displayName;
  }

  std::wstring targetPathW;
  if (explicitPath) {
    targetPathW = str::widen(*explicitPath);
    if (targetPathW.empty()) return toResult(invalidField("path", "保存路径格式无效"));
  } else {
    if (!picker) return toResult(makeError(500, "io_error", "当前环境未配置文件保存对话框", {}, channelId));
    bool expected = false;
    if (!d.captureDialogBusy.compare_exchange_strong(expected, true)) {
      return toResult(busyError("文件保存对话框已打开，请先完成选择", channelId));
    }
    struct Guard {
      std::atomic<bool>& flag;
      ~Guard() { flag.store(false); }
    } guard{d.captureDialogBusy};

    std::string safePrefix;
    for (char c : chName) {
      if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' ||
          c == '_')
        safePrefix += c;
    }
    if (safePrefix.empty()) safePrefix = "can";
    const std::wstring title = L"选择 CAN 实时存盘日志保存位置";
    const std::wstring label = format == "txt" ? L"文本文件 (*.txt)" : L"CSV 表格 (*.csv)";
    const std::wstring spec = format == "txt" ? L"*.txt" : L"*.csv";
    const std::wstring ext = format == "txt" ? L"txt" : L"csv";
    const std::wstring suggested = str::widen(safePrefix + "_can_capture.") + ext;
    std::string pickErr;
    const auto picked = picker->pickSaveFile(title, label, spec, ext, suggested, &pickErr);
    if (!picked) {
      if (!pickErr.empty()) return toResult(makeError(500, "io_error", pickErr, {}, channelId));
      return okResult(Json{{"cancelled", true}});
    }
    targetPathW = *picked;
  }

  std::shared_ptr<CanDiskLogger> logger;
  uint64_t gen = 0;
  {
    std::lock_guard<std::mutex> lock(d.mu);
    if (d.shuttingDown) return toResult(shuttingDownError());
    ChannelRuntime* rt = d.runtime(channelId);
    if (!rt || rt->state != ChState::Running || !rt->inst) {
      return toResult(invalidState(*rt, "通道已停止，实时存盘未启动"));
    }
    if (rt->inst->can.logger && rt->inst->can.logger->isActive()) {
      return toResult(busyError("实时存盘已在运行中", channelId));
    }
    if (!rt->inst->can.logger) rt->inst->can.logger = std::make_shared<CanDiskLogger>();
    logger = rt->inst->can.logger;
    gen = rt->inst->generation;
  }

  std::string startErr;
  if (!logger->start(targetPathW, format, static_cast<uint32_t>(maxMb.value_or(0)), startErr)) {
    return toResult(makeError(500, "io_error", startErr, {}, channelId));
  }

  Json status = logger->statusJson();
  {
    std::lock_guard<std::mutex> lock(d.mu);
    ChannelRuntime* rt = d.runtime(channelId);
    if (rt && rt->inst && rt->inst->generation == gen) {
      Json ev = status;
      ev["channelId"] = channelId;
      d.emit("can.capture", std::move(ev));
    } else {
      logger->stop();
      return toResult(invalidState(*rt, "通道已停止"));
    }
  }
  return okResult(Json{{"cancelled", false}, {"capture", std::move(status)}});
}

ApiResult Engine::canStopCapture(const std::string& channelId) {
  Impl& d = *impl_;
  std::shared_ptr<CanDiskLogger> logger;
  uint64_t gen = 0;
  {
    std::lock_guard<std::mutex> lock(d.mu);
    if (d.shuttingDown) return toResult(shuttingDownError());
    ChannelRuntime* rt = d.runtime(channelId);
    const project::Channel* ch = d.project.findChannel(channelId);
    if (!rt || !ch) return toResult(notFound("通道不存在"));
    if (ch->type() != project::ChannelType::CanFd) {
      return toResult(makeError(501, "unsupported", "只有 CAN/CANFD 通道支持实时存盘", {}, channelId));
    }
    if (!rt->inst || !rt->inst->can.logger) {
      return okResult(Json{{"capture", Json{{"active", false}}}});
    }
    logger = rt->inst->can.logger;
    gen = rt->inst->generation;
  }
  Json status = logger->stop();
  {
    std::lock_guard<std::mutex> lock(d.mu);
    ChannelRuntime* rt = d.runtime(channelId);
    if (rt && rt->inst && rt->inst->generation == gen) {
      Json ev = status;
      ev["channelId"] = channelId;
      d.emit("can.capture", std::move(ev));
    }
  }
  return okResult(Json{{"capture", std::move(status)}});
}

ApiResult Engine::canStartBaudDetect(const std::string& channelId, const Json& body) {
  Impl& d = *impl_;
  if (!body.is_object()) return toResult(invalidRequest("", "请求体应为 JSON 对象"));
  if (auto k = firstUnknown(body, {"subChannel", "mode", "detectCanFd", "dwellMs", "brpMin",
                                   "brpMax", "samplePointPct", "sjw"})) {
    return toResult(invalidRequest(*k, *k + "：未知字段"));
  }
  std::optional<int64_t> subCh, dwellMs, brpMin, brpMax, sjw;
  if (auto e = readIntField(body, "subChannel", false, 0, 3, subCh)) return toResult(*e);
  if (auto e = readIntField(body, "dwellMs", false, 100, 2000, dwellMs)) return toResult(*e);
  if (auto e = readIntField(body, "brpMin", false, 1, 1024, brpMin)) return toResult(*e);
  if (auto e = readIntField(body, "brpMax", false, 1, 1024, brpMax)) return toResult(*e);
  if (auto e = readIntField(body, "sjw", false, 1, 4, sjw)) return toResult(*e);
  std::string mode = "quick";
  if (const auto it = body.find("mode"); it != body.end()) {
    if (!it->is_string()) return toResult(invalidRequest("mode", "mode 应为字符串"));
    mode = it->get<std::string>();
    if (mode != "quick" && mode != "full") {
      return toResult(invalidField("mode", "mode 应为 quick 或 full"));
    }
  }
  bool detectCanFd = true;
  if (auto e = readBoolField(body, "detectCanFd", true, detectCanFd)) return toResult(*e);
  double samplePt = 75.0;
  if (const auto it = body.find("samplePointPct"); it != body.end()) {
    if (!it->is_number()) return toResult(invalidRequest("samplePointPct", "samplePointPct 应为数字"));
    samplePt = it->get<double>();
    if (samplePt < 50.0 || samplePt > 90.0) {
      return toResult(invalidField("samplePointPct", "samplePointPct 应在 50 到 90 之间"));
    }
  }

  BaudDetectSpec spec;
  spec.subChannel = static_cast<uint8_t>(subCh.value_or(0));
  spec.mode = mode;
  spec.detectCanFd = detectCanFd;
  spec.dwellMs = static_cast<uint32_t>(dwellMs.value_or(350));
  spec.brpMin = static_cast<uint16_t>(brpMin.value_or(1));
  spec.brpMax = static_cast<uint16_t>(brpMax.value_or(64));
  spec.samplePointPct = samplePt;
  spec.sjw = static_cast<uint8_t>(sjw.value_or(1));
  if (spec.brpMin > spec.brpMax) {
    return toResult(invalidField("brpMin", "起始 BRP 不能大于结束 BRP"));
  }

  std::shared_ptr<CanBaudDetector> prevFinished;
  std::shared_ptr<CanBaudDetector> created;
  {
    std::lock_guard<std::mutex> lock(d.mu);
    if (d.shuttingDown) return toResult(shuttingDownError());
    ChannelRuntime* rt = d.runtime(channelId);
    const project::Channel* ch = d.project.findChannel(channelId);
    if (!rt || !ch) return toResult(notFound("通道不存在"));
    if (ch->type() != project::ChannelType::CanFd) {
      return toResult(
          makeError(501, "unsupported", "只有 CAN/CANFD 通道支持波特率识别", {}, channelId));
    }
    if (rt->state != ChState::Running || !rt->inst || !rt->inst->transport) {
      return toResult(invalidState(*rt, "通道未运行，不能识别波特率"));
    }
    const auto& s = std::get<project::CanFdSettings>(ch->settings);
    if (spec.subChannel >= s.channelCount) {
      return channelError(invalidField("subChannel", "CAN 子通道号超出当前设备通道数"), channelId);
    }
    if (spec.mode == "full" && spec.subChannel == 3) {
      return channelError(invalidField("mode", "CAN3 仅支持常用波特率（请使用快速识别）"), channelId);
    }
    if (rt->inst->can.txScheduler && rt->inst->can.txScheduler->isRunning()) {
      return toResult(busyError("正在执行周期或分组发送，请先停止后再识别波特率", channelId));
    }
    if (rt->inst->can.baudDetector && rt->inst->can.baudDetector->isRunning()) {
      return toResult(busyError("波特率识别已在运行中", channelId));
    }
    hal::CanTransport* ct = rt->inst->transport->asCanTransport();
    if (!ct) return toResult(makeError(501, "unsupported", "通道传输不支持 CAN", {}, channelId));

    const auto* model = zqwl::findModelByZlgType(s.deviceType);
    spec.supportsCanFd = model ? model->supportsCanFd : true;
    spec.driverMode = s.driverMode;
    spec.restoreCfg = s.channels[spec.subChannel];
    prevFinished = std::move(rt->inst->can.baudDetector);
    created = std::make_shared<CanBaudDetector>(d, channelId, rt->inst->generation, ct,
                                                &rt->inst->can.rxFrameCounter[spec.subChannel],
                                                std::move(spec));
    rt->inst->can.baudDetector = created;
  }
  prevFinished.reset();
  created->start();
  return okResult(Json{{"detect", created->statusJson()}});
}

ApiResult Engine::canStopBaudDetect(const std::string& channelId) {
  Impl& d = *impl_;
  std::shared_ptr<CanBaudDetector> det;
  {
    std::lock_guard<std::mutex> lock(d.mu);
    if (d.shuttingDown) return toResult(shuttingDownError());
    ChannelRuntime* rt = d.runtime(channelId);
    const project::Channel* ch = d.project.findChannel(channelId);
    if (!rt || !ch) return toResult(notFound("通道不存在"));
    if (ch->type() != project::ChannelType::CanFd) {
      return toResult(
          makeError(501, "unsupported", "只有 CAN/CANFD 通道支持波特率识别", {}, channelId));
    }
    if (!rt->inst || !rt->inst->can.baudDetector) {
      return okResult(Json{{"detect", Json{{"running", false}}}});
    }
    det = rt->inst->can.baudDetector;
    det->signalStop();
  }
  det->stopAndJoin();
  return okResult(Json{{"detect", det->statusJson()}});
}

}  // namespace edt::engine
