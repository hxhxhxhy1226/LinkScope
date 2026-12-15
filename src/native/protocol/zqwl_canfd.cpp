#include "protocol/zqwl_canfd.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace edt::zqwl {
namespace {

const std::array<DeviceModelSpec, 6> kModels = {{
    {0x0100, "UCANFD-200", "USB-CANFD 双通道", 2, true, 41},
    {0x0101, "UCANFD-100", "USB-CANFD 单通道", 1, true, 42},
    {0x0102, "UCAN-201", "USB-CAN 双通道", 2, false, 4},
    {0x0103, "UCAN-101", "USB-CAN 单通道", 1, false, 3},
    {0x0104, "UCAN-401", "USB-CAN 四通道", 4, false, 200},
    {0x0105, "UCANFD-400", "USB-CANFD 四通道", 4, true, 201},
}};

constexpr std::array<uint32_t, 15> kArbBauds = {
    1000000, 800000, 500000, 400000, 250000, 200000, 125000, 100000,
    50000,   40000,  25000,  20000,  15000,  10000,  5000,
};

constexpr std::array<uint32_t, 11> kDataBauds = {
    5000000, 4000000, 2000000, 1000000, 800000, 500000,
    400000,  250000,  200000,  125000,  100000,
};

std::array<uint8_t, kConfigFrameBytes> makeConfigPacket(uint8_t cmd, uint8_t rw) {
  std::array<uint8_t, kConfigFrameBytes> p{};
  p[0] = 0x49;
  p[1] = 0x3B;
  p[2] = cmd;
  p[3] = rw;
  p[20] = 0x45;
  p[21] = 0x2E;
  return p;
}

void writeU16Be(uint8_t* dst, uint16_t v) {
  dst[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
  dst[1] = static_cast<uint8_t>(v & 0xFF);
}

void writeU32Be(uint8_t* dst, uint32_t v) {
  dst[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
  dst[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
  dst[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
  dst[3] = static_cast<uint8_t>(v & 0xFF);
}

uint16_t readU16Be(const uint8_t* src) {
  return static_cast<uint16_t>((uint16_t(src[0]) << 8) | uint16_t(src[1]));
}

uint32_t readU32Be(const uint8_t* src) {
  return (uint32_t(src[0]) << 24) | (uint32_t(src[1]) << 16) | (uint32_t(src[2]) << 8) |
         uint32_t(src[3]);
}

void writeU16Le(uint8_t* dst, uint16_t v) {
  dst[0] = static_cast<uint8_t>(v & 0xFF);
  dst[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}

void writeU32Le(uint8_t* dst, uint32_t v) {
  dst[0] = static_cast<uint8_t>(v & 0xFF);
  dst[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
  dst[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
  dst[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

uint16_t readU16Le(const uint8_t* src) {
  return static_cast<uint16_t>(uint16_t(src[0]) | (uint16_t(src[1]) << 8));
}

uint32_t readU32Le(const uint8_t* src) {
  return uint32_t(src[0]) | (uint32_t(src[1]) << 8) | (uint32_t(src[2]) << 16) |
         (uint32_t(src[3]) << 24);
}

void appendHexBytes(const uint8_t* src, size_t n, std::string& out) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  for (size_t i = 0; i < n; ++i) {
    const uint8_t b = src[i];
    out.push_back(kHex[(b >> 4) & 0x0F]);
    out.push_back(kHex[b & 0x0F]);
  }
}

std::string trimAsciiField(const uint8_t* p, size_t maxLen) {
  size_t len = 0;
  while (len < maxLen && p[len] != 0) ++len;
  while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\r' || p[len - 1] == '\n')) --len;
  std::string s;
  s.reserve(len);
  for (size_t i = 0; i < len; ++i) {
    const unsigned char c = p[i];
    if (c >= 0x20 && c < 0x7F) s.push_back(static_cast<char>(c));
  }
  return s;
}

bool parseHex4(std::string_view s, uint16_t& out) {
  if (s.size() < 4) return false;
  uint16_t v = 0;
  for (size_t i = 0; i < 4; ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    uint16_t d = 0;
    if (c >= '0' && c <= '9') d = static_cast<uint16_t>(c - '0');
    else if (c >= 'a' && c <= 'f') d = static_cast<uint16_t>(10 + (c - 'a'));
    else if (c >= 'A' && c <= 'F') d = static_cast<uint16_t>(10 + (c - 'A'));
    else return false;
    v = static_cast<uint16_t>((v << 4) | d);
  }
  out = v;
  return true;
}

std::string toUpperAscii(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return out;
}

std::string formatBaudLabel(uint32_t baud) {
  char buf[32];
  if (baud >= 1'000'000 && baud % 1'000'000 == 0) {
    std::snprintf(buf, sizeof(buf), "%uMbps", baud / 1'000'000);
  } else if (baud >= 1'000 && baud % 1'000 == 0) {
    std::snprintf(buf, sizeof(buf), "%ukbps", baud / 1'000);
  } else {
    std::snprintf(buf, sizeof(buf), "%ubps", baud);
  }
  return buf;
}

std::string formatPctLabel(double pct) {
  char buf[32];
  const double rounded = std::round(pct);
  if (std::fabs(pct - rounded) < 0.05) {
    std::snprintf(buf, sizeof(buf), "%d%%", static_cast<int>(rounded));
  } else {
    std::snprintf(buf, sizeof(buf), "%.1f%%", pct);
  }
  return buf;
}

bool parseHexU32(std::string_view s, uint32_t& out) {
  if (s.empty() || s.size() > 8) return false;
  uint32_t v = 0;
  for (unsigned char c : s) {
    uint32_t d = 0;
    if (c >= '0' && c <= '9') d = static_cast<uint32_t>(c - '0');
    else if (c >= 'a' && c <= 'f') d = static_cast<uint32_t>(10 + (c - 'a'));
    else if (c >= 'A' && c <= 'F') d = static_cast<uint32_t>(10 + (c - 'A'));
    else return false;
    v = (v << 4) | d;
  }
  out = v;
  return true;
}

}  // namespace

const std::array<DeviceModelSpec, 6>& deviceModels() { return kModels; }

const DeviceModelSpec* findModelByPid(uint16_t pid) {
  for (const auto& m : kModels) {
    if (m.pid == pid) return &m;
  }
  return nullptr;
}

const DeviceModelSpec* findModelByZlgType(uint32_t zlgDeviceType) {
  for (const auto& m : kModels) {
    if (m.zlgDeviceType == zlgDeviceType) return &m;
  }
  return nullptr;
}

bool parseVidPidFromHardwareId(std::string_view hwId, uint16_t& vid, uint16_t& pid) {
  const std::string up = toUpperAscii(hwId);
  const size_t vPos = up.find("VID_");
  const size_t pPos = up.find("PID_");
  if (vPos == std::string::npos || pPos == std::string::npos) return false;
  uint16_t v = 0;
  uint16_t p = 0;
  if (!parseHex4(std::string_view(up).substr(vPos + 4), v)) return false;
  if (!parseHex4(std::string_view(up).substr(pPos + 4), p)) return false;
  vid = v;
  pid = p;
  return true;
}

std::optional<uint8_t> arbBaudToCode(uint32_t baud) {
  for (size_t i = 0; i < kArbBauds.size(); ++i) {
    if (kArbBauds[i] == baud) return static_cast<uint8_t>(i);
  }
  return std::nullopt;
}

std::optional<uint32_t> arbCodeToBaud(uint8_t code) {
  if (code < kArbBauds.size()) return kArbBauds[code];
  return std::nullopt;
}

std::optional<uint8_t> dataBaudToCode(uint32_t baud) {
  for (size_t i = 0; i < kDataBauds.size(); ++i) {
    if (kDataBauds[i] == baud) return static_cast<uint8_t>(i);
  }
  return std::nullopt;
}

std::optional<uint32_t> dataCodeToBaud(uint8_t code) {
  if (code < kDataBauds.size()) return kDataBauds[code];
  return std::nullopt;
}

const std::array<uint32_t, 15>& presetArbBauds() { return kArbBauds; }
const std::array<uint32_t, 11>& presetDataBauds() { return kDataBauds; }

bool isValidCanDlc(uint8_t dlc) { return dlc <= 8; }

bool isValidCanFdDlc(uint8_t dlc) {
  if (dlc <= 8) return true;
  switch (dlc) {
    case 12:
    case 16:
    case 20:
    case 24:
    case 32:
    case 48:
    case 64:
      return true;
    default:
      return false;
  }
}

uint8_t normalizeCanFdDlc(size_t len) {
  if (len <= 8) return static_cast<uint8_t>(len);
  if (len <= 12) return 12;
  if (len <= 16) return 16;
  if (len <= 20) return 20;
  if (len <= 24) return 24;
  if (len <= 32) return 32;
  if (len <= 48) return 48;
  return 64;
}

bool isValidBitTiming(const BitTiming& t) {
  return t.brp >= 1 && t.brp <= 1024 && t.tseg1 >= 1 && t.tseg1 <= 16 && t.tseg2 >= 1 &&
         t.tseg2 <= 8 && t.sjw >= 1 && t.sjw <= 4;
}

double actualBaud(const BitTiming& t) {
  if (t.brp == 0) return 0.0;
  const double tq = 1.0 + static_cast<double>(t.tseg1) + static_cast<double>(t.tseg2);
  return static_cast<double>(kZqwlClockHz) / (tq * static_cast<double>(t.brp));
}

double samplePointPct(const BitTiming& t) {
  const double total = 1.0 + static_cast<double>(t.tseg1) + static_cast<double>(t.tseg2);
  return (1.0 + static_cast<double>(t.tseg1)) * 100.0 / total;
}

uint32_t encodeZlgTimingWord(const BitTiming& t) {
  return ((static_cast<uint32_t>(t.brp) & 0xFFu) << 24) | 0x00800000u |
         ((static_cast<uint32_t>(t.sjw - 1) & 0x03u) << 16) |
         ((static_cast<uint32_t>(t.tseg1) & 0xFFu) << 8) | (static_cast<uint32_t>(t.tseg2) & 0xFFu);
}

bool decodeZlgTimingWord(uint32_t word, BitTiming& out) {
  BitTiming t;
  t.brp = static_cast<uint16_t>((word >> 24) & 0xFFu);
  t.sjw = static_cast<uint8_t>(((word >> 16) & 0x03u) + 1u);
  t.tseg1 = static_cast<uint8_t>((word >> 8) & 0xFFu);
  t.tseg2 = static_cast<uint8_t>(word & 0xFFu);
  if (!isValidBitTiming(t)) return false;
  out = t;
  return true;
}

std::vector<BitTimingCandidate> calculateBitTimings(uint32_t targetBaud, uint8_t sjw,
                                                    bool requireTseg2GeSjw, double maxDiffPct,
                                                    size_t maxResults) {
  std::vector<BitTimingCandidate> results;
  if (targetBaud == 0 || sjw < 1 || sjw > 4 || maxDiffPct < 0.0 || maxResults == 0) return results;

  for (uint8_t tseg2 = 1; tseg2 <= 8; ++tseg2) {
    if (requireTseg2GeSjw && tseg2 < sjw) continue;
    for (uint8_t tseg1 = 1; tseg1 <= 16; ++tseg1) {
      const uint32_t totalTq = 1u + tseg1 + tseg2;
      const double idealBrp =
          static_cast<double>(kZqwlClockHz) / (static_cast<double>(targetBaud) * totalTq);
      const long minBrp = std::max(1L, static_cast<long>(std::floor(idealBrp)) - 1L);
      const long maxBrp = std::min(1024L, static_cast<long>(std::ceil(idealBrp)) + 1L);
      for (long brp = minBrp; brp <= maxBrp; ++brp) {
        BitTiming t{static_cast<uint16_t>(brp), tseg1, tseg2, sjw};
        const double baud = actualBaud(t);
        const double diffPct =
            std::fabs(baud - static_cast<double>(targetBaud)) * 100.0 / static_cast<double>(targetBaud);
        if (diffPct > maxDiffPct + 1e-9) continue;
        BitTimingCandidate c;
        c.timing = t;
        c.actualBaud = baud;
        c.samplePointPct = samplePointPct(t);
        c.diffPct = diffPct;
        c.zlgValue = encodeZlgTimingWord(t);
        char hexBuf[16];
        std::snprintf(hexBuf, sizeof(hexBuf), "%08X", c.zlgValue);
        c.zlgValueHex = hexBuf;
        results.push_back(std::move(c));
      }
    }
  }

  std::sort(results.begin(), results.end(), [](const BitTimingCandidate& a, const BitTimingCandidate& b) {
    if (std::fabs(a.diffPct - b.diffPct) > 1e-6) return a.diffPct < b.diffPct;
    // Prefer standard CIA 75%-80% sample points, breaking ties by lower BRP.
    const double da = std::fabs(a.samplePointPct - 77.5);
    const double db = std::fabs(b.samplePointPct - 77.5);
    if (std::fabs(da - db) > 0.25) return da < db;
    if (a.timing.brp != b.timing.brp) return a.timing.brp < b.timing.brp;
    return a.timing.tseg1 < b.timing.tseg1;
  });

  if (results.size() > maxResults) results.resize(maxResults);
  return results;
}

std::string formatZlgCustomBaudString(const BitTiming& arb, const BitTiming& data) {
  const uint32_t ab = static_cast<uint32_t>(std::llround(actualBaud(arb)));
  const uint32_t db = static_cast<uint32_t>(std::llround(actualBaud(data)));
  char buf[128];
  std::snprintf(buf, sizeof(buf), "%s(%s),%s(%s),(60,%08X,%08X)", formatBaudLabel(ab).c_str(),
                formatPctLabel(samplePointPct(arb)).c_str(), formatBaudLabel(db).c_str(),
                formatPctLabel(samplePointPct(data)).c_str(), encodeZlgTimingWord(arb),
                encodeZlgTimingWord(data));
  return buf;
}

bool parseZlgCustomBaudString(std::string_view s, BitTiming& arb, BitTiming& data) {
  const size_t open = s.rfind('(');
  const size_t close = s.rfind(')');
  if (open == std::string_view::npos || close == std::string_view::npos || close <= open + 1)
    return false;
  std::string compact;
  compact.reserve(close - open - 1);
  for (size_t i = open + 1; i < close; ++i) {
    if (!std::isspace(static_cast<unsigned char>(s[i]))) compact.push_back(s[i]);
  }
  const size_t c1 = compact.find(',');
  if (c1 == std::string::npos) return false;
  const size_t c2 = compact.find(',', c1 + 1);
  if (c2 == std::string::npos) return false;
  if (compact.find(',', c2 + 1) != std::string::npos) return false;
  const std::string_view clkStr = std::string_view(compact).substr(0, c1);
  const std::string_view arbHex = std::string_view(compact).substr(c1 + 1, c2 - c1 - 1);
  const std::string_view dataHex = std::string_view(compact).substr(c2 + 1);
  if (clkStr != "60") return false;
  uint32_t arbWord = 0;
  uint32_t dataWord = 0;
  if (!parseHexU32(arbHex, arbWord) || !parseHexU32(dataHex, dataWord)) return false;
  BitTiming a{};
  BitTiming d{};
  if (!decodeZlgTimingWord(arbWord, a) || !decodeZlgTimingWord(dataWord, d)) return false;
  arb = a;
  data = d;
  return true;
}

std::array<uint8_t, kConfigFrameBytes> encodeReadDeviceInfo() { return makeConfigPacket(0x40, 0x52); }

std::array<uint8_t, kConfigFrameBytes> encodeReadSerialNumber() { return makeConfigPacket(0x41, 0x52); }

std::array<uint8_t, kConfigFrameBytes> encodeReadChannelParam(uint8_t channel) {
  auto p = makeConfigPacket(0x42, 0x52);
  p[4] = channel & 0x03;
  return p;
}

std::array<uint8_t, kConfigFrameBytes> encodeReadFilter(uint8_t channel, uint8_t group) {
  auto p = makeConfigPacket(0x43, 0x52);
  p[4] = channel & 0x03;
  p[5] = group;
  return p;
}

bool encodeWriteChannelParam(const ChannelParamCmd& cmd, std::array<uint8_t, kConfigFrameBytes>& out,
                             std::string* error) {
  if (cmd.channel > 3) {
    if (error) *error = "CAN 通道号须在 0 到 3 之间";
    return false;
  }
  if (cmd.customBaud && cmd.channel == 3) {
    if (error) *error = "CAN3 仅支持常用波特率码，不支持自定义波特率";
    return false;
  }
  out = makeConfigPacket(0x42, 0x57);
  out[4] = cmd.channel;
  out[5] = cmd.customBaud ? 0x01 : 0x00;

  if (cmd.customBaud) {
    if (!isValidBitTiming(cmd.arbTiming) || !isValidBitTiming(cmd.dataTiming)) {
      if (error) *error = "自定义波特率位时序参数超出范围";
      return false;
    }
    out[6] = 0x00;
    out[7] = static_cast<uint8_t>(cmd.arbTiming.sjw - 1);
    out[8] = static_cast<uint8_t>(cmd.arbTiming.tseg1 - 1);
    out[9] = static_cast<uint8_t>(cmd.arbTiming.tseg2 - 1);
    writeU16Be(&out[10], cmd.arbTiming.brp);
    out[12] = static_cast<uint8_t>(cmd.dataTiming.sjw - 1);
    out[13] = static_cast<uint8_t>(cmd.dataTiming.tseg1 - 1);
    out[14] = static_cast<uint8_t>(cmd.dataTiming.tseg2 - 1);
    writeU16Be(&out[15], cmd.dataTiming.brp);
  } else {
    const auto aCode = arbBaudToCode(cmd.arbBaud);
    const auto dCode = dataBaudToCode(cmd.dataBaud);
    if (!aCode) {
      if (error) *error = "仲裁域波特率不在常用波特率列表中";
      return false;
    }
    if (!dCode) {
      if (error) *error = "数据域波特率不在常用波特率列表中";
      return false;
    }
    out[6] = static_cast<uint8_t>((*aCode << 4) | (*dCode & 0x0F));
  }
  out[17] = cmd.filterMasterEnable ? 0x01 : 0x00;
  return true;
}

bool encodeWriteFilter(const FilterCmd& cmd, std::array<uint8_t, kConfigFrameBytes>& out,
                       std::string* error) {
  if (cmd.channel > 3) {
    if (error) *error = "CAN 通道号须在 0 到 3 之间";
    return false;
  }
  if (cmd.group >= kMaxFiltersPerChannel) {
    if (error) *error = "滤波器组号须在 0 到 13 之间";
    return false;
  }
  const uint32_t maxId = cmd.extended ? 0x1FFFFFFFu : 0x7FFu;
  if (cmd.acceptId > maxId || cmd.mask > maxId) {
    if (error) *error = cmd.extended ? "扩展帧滤波 ID 与掩码须在 0x0 到 0x1FFFFFFF 之间"
                                     : "标准帧滤波 ID 与掩码须在 0x0 到 0x7FF 之间";
    return false;
  }
  out = makeConfigPacket(0x43, 0x57);
  out[4] = cmd.channel;
  out[5] = cmd.group;
  out[6] = cmd.enabled ? 0x01 : 0x00;
  out[7] = cmd.extended ? 0x01 : 0x00;
  writeU32Be(&out[8], cmd.acceptId & maxId);
  writeU32Be(&out[12], cmd.mask & maxId);
  return true;
}

std::array<uint8_t, kConfigFrameBytes> encodeSystemControl(const SystemControlCmd& cmd) {
  auto p = makeConfigPacket(0x44, 0x57);
  p[4] = cmd.saveToFlash ? 0x01 : 0x00;
  p[5] = cmd.reset ? 0x01 : 0x00;
  for (size_t i = 0; i < 4; ++i) p[6 + i] = cmd.channelEnable[i] ? 0x01 : 0x00;
  return p;
}

bool decodeConfigPacket(const uint8_t* data, size_t len, ConfigPacket& out) {
  if (!data || len != kConfigFrameBytes) return false;
  if (data[0] != 0x49 || data[1] != 0x3B || data[20] != 0x45 || data[21] != 0x2E) return false;
  out.cmd = data[2];
  out.rw = data[3];
  std::memcpy(out.payload.data(), data + 4, 16);
  return true;
}

DeviceInfoReply parseDeviceInfoReply(const ConfigPacket& pkt) {
  DeviceInfoReply r;
  r.model = trimAsciiField(pkt.payload.data(), 12);
  r.firmwareVersion = trimAsciiField(pkt.payload.data() + 12, 4);
  return r;
}

std::string parseSerialNumberReply(const ConfigPacket& pkt) {
  std::string out;
  out.reserve(16);
  appendHexBytes(pkt.payload.data(), 8, out);
  return out;
}

uint16_t modbusCrc16(const uint8_t* data, size_t len) {
  uint16_t crc = 0xFFFFu;
  if (!data) return crc;
  for (size_t i = 0; i < len; ++i) {
    crc ^= static_cast<uint16_t>(data[i]);
    for (int bit = 0; bit < 8; ++bit) {
      if ((crc & 0x0001u) != 0) {
        crc = static_cast<uint16_t>((crc >> 1) ^ 0xA001u);
      } else {
        crc = static_cast<uint16_t>(crc >> 1);
      }
    }
  }
  return crc;
}

uint16_t devConfigPageCount(uint8_t channelCount) {
  return channelCount >= 3 ? 2 : 1;
}

std::array<uint8_t, kDevStructBytes> serializeDevConfig(const DevConfig& dev) {
  std::array<uint8_t, kDevStructBytes> out{};
  std::memcpy(&out[0], dev.softVer.data(), 4);
  std::memcpy(&out[4], dev.model.data(), 12);
  std::memcpy(&out[16], dev.serialDate.data(), 4);
  for (size_t i = 0; i < 3; ++i) {
    writeU32Le(&out[20 + i * 4], dev.serialCpuId[i]);
  }
  std::memcpy(&out[32], dev.bootVer.data(), 4);
  out[36] = dev.updateFlag;
  out[37] = dev.canRepeaterDir;
  out[38] = dev.useDllFlag;
  out[39] = dev.protocolVer;

  for (size_t ch = 0; ch < 4; ++ch) {
    const size_t base = 40 + ch * 128;
    const auto& c = dev.channels[ch];
    out[base + 0] = c.canTypeFilter;
    out[base + 1] = c.enableFlag;
    out[base + 2] = c.resv2;
    out[base + 3] = c.resv3;
    out[base + 4] = c.baud.selfFlag;
    out[base + 5] = c.baud.arbitData;
    out[base + 6] = c.baud.arbSjw;
    out[base + 7] = c.baud.arbTseg1;
    out[base + 8] = c.baud.arbTseg2;
    out[base + 9] = c.baud.dataSjw;
    out[base + 10] = c.baud.dataTseg1;
    out[base + 11] = c.baud.dataTseg2;
    writeU16Le(&out[base + 12], c.baud.arbBrp);
    writeU16Le(&out[base + 14], c.baud.dataBrp);
    for (size_t f = 0; f < kMaxFiltersPerChannel; ++f) {
      const size_t fOff = base + 16 + f * 8;
      writeU32Le(&out[fOff + 0], c.filters[f].enFrameTypeMaskId);
      writeU32Le(&out[fOff + 4], c.filters[f].id);
    }
  }
  return out;
}

bool deserializeDevConfig(const uint8_t* data, size_t len, DevConfig& out) {
  if (!data || len < kDevStructBytes) return false;
  out = DevConfig{};
  std::memcpy(out.softVer.data(), &data[0], 4);
  std::memcpy(out.model.data(), &data[4], 12);
  std::memcpy(out.serialDate.data(), &data[16], 4);
  for (size_t i = 0; i < 3; ++i) {
    out.serialCpuId[i] = readU32Le(&data[20 + i * 4]);
  }
  std::memcpy(out.bootVer.data(), &data[32], 4);
  out.updateFlag = data[36];
  out.canRepeaterDir = data[37];
  out.useDllFlag = data[38];
  out.protocolVer = data[39];

  for (size_t ch = 0; ch < 4; ++ch) {
    const size_t base = 40 + ch * 128;
    auto& c = out.channels[ch];
    c.canTypeFilter = data[base + 0];
    c.enableFlag = data[base + 1];
    c.resv2 = data[base + 2];
    c.resv3 = data[base + 3];
    c.baud.selfFlag = data[base + 4];
    c.baud.arbitData = data[base + 5];
    c.baud.arbSjw = data[base + 6];
    c.baud.arbTseg1 = data[base + 7];
    c.baud.arbTseg2 = data[base + 8];
    c.baud.dataSjw = data[base + 9];
    c.baud.dataTseg1 = data[base + 10];
    c.baud.dataTseg2 = data[base + 11];
    c.baud.arbBrp = readU16Le(&data[base + 12]);
    c.baud.dataBrp = readU16Le(&data[base + 14]);
    for (size_t f = 0; f < kMaxFiltersPerChannel; ++f) {
      const size_t fOff = base + 16 + f * 8;
      c.filters[f].enFrameTypeMaskId = readU32Le(&data[fOff + 0]);
      c.filters[f].id = readU32Le(&data[fOff + 4]);
    }
  }
  return true;
}

std::string devConfigModelString(const DevConfig& dev) {
  return trimAsciiField(dev.model.data(), dev.model.size());
}

std::string devConfigSoftVerString(const DevConfig& dev) {
  return trimAsciiField(dev.softVer.data(), dev.softVer.size());
}

std::string devConfigBootVerString(const DevConfig& dev) {
  return trimAsciiField(dev.bootVer.data(), dev.bootVer.size());
}

std::string devConfigSerialString(const DevConfig& dev) {
  bool anyNonZero = false;
  for (uint8_t b : dev.serialDate) {
    if (b != 0) anyNonZero = true;
  }
  for (uint32_t w : dev.serialCpuId) {
    if (w != 0) anyNonZero = true;
  }
  if (!anyNonZero) return {};

  std::string out;
  const size_t cpuCount = (dev.serialCpuId[1] == 0 && dev.serialCpuId[2] == 0) ? 1 : 3;
  out.reserve((4 + cpuCount * 4) * 2);
  appendHexBytes(dev.serialDate.data(), dev.serialDate.size(), out);
  for (size_t i = 0; i < cpuCount; ++i) {
    uint8_t le[4];
    writeU32Le(le, dev.serialCpuId[i]);
    appendHexBytes(le, 4, out);
  }
  return out;
}

std::array<uint8_t, kDevConfigReadReqBytes> encodeDevConfigReadReq(uint16_t page) {
  return {0x49,
          0x3B,
          0x00,
          static_cast<uint8_t>((page >> 8) & 0xFF),
          static_cast<uint8_t>(page & 0xFF),
          0x01,
          0x00,
          0x00,
          0x00,
          0x45,
          0x2E};
}

namespace {
std::array<uint8_t, kDevConfigFrameBytes> encodeDevConfigPageCommon(
    uint8_t op, uint16_t page, const std::array<uint8_t, kDevStructBytes>& devBytes) {
  std::array<uint8_t, kDevConfigFrameBytes> pkt{};
  pkt[0] = 0x49;
  pkt[1] = 0x3B;
  pkt[2] = op;
  writeU16Be(&pkt[3], page);
  pkt[5] = 0x20;
  pkt[6] = 0x00;
  const size_t startOff = static_cast<size_t>(page) * kDevPagePayloadBytes;
  if (startOff < kDevStructBytes) {
    const size_t copyLen = std::min(kDevPagePayloadBytes, kDevStructBytes - startOff);
    std::memcpy(&pkt[7], &devBytes[startOff], copyLen);
  }
  const uint16_t crc = modbusCrc16(pkt.data(), 529);
  writeU16Be(&pkt[529], crc);
  pkt[531] = 0x45;
  pkt[532] = 0x2E;
  return pkt;
}
}  // namespace

std::array<uint8_t, kDevConfigFrameBytes> encodeDevConfigWritePage(
    uint16_t page, const std::array<uint8_t, kDevStructBytes>& devBytes) {
  return encodeDevConfigPageCommon(0x01, page, devBytes);
}

std::array<uint8_t, kDevConfigFrameBytes> encodeDevConfigReplyPage(
    uint16_t page, const std::array<uint8_t, kDevStructBytes>& devBytes) {
  return encodeDevConfigPageCommon(0x00, page, devBytes);
}

void padUsbCdcTxIfNeeded(std::vector<uint8_t>& wire, uint8_t channelCount) {
  if (channelCount == 1 && !wire.empty() && (wire.size() % kUsbCdcPacketBytes) == 0) {
    wire.push_back(0xFF);
    wire.push_back(0xFF);
    wire.push_back(0xFF);
    wire.push_back(0xFF);
  }
}

bool encodeCanFrame(const CanFrame& frame, std::vector<uint8_t>& out, std::string* error) {
  if (frame.channel > 7) {
    if (error) *error = "CAN 通道号超出范围";
    return false;
  }
  const uint32_t maxId = frame.format == FrameFormat::Extended ? 0x1FFFFFFFu : 0x7FFu;
  if (frame.id > maxId) {
    if (error) *error = frame.format == FrameFormat::Extended
                            ? "扩展帧 ID 须在 0x0 到 0x1FFFFFFF 之间"
                            : "标准帧 ID 须在 0x0 到 0x7FF 之间";
    return false;
  }
  if (frame.protocol == Protocol::CanFd) {
    if (frame.type == FrameType::Remote) {
      if (error) *error = "CANFD 协议不支持远程帧";
      return false;
    }
    if (!isValidCanFdDlc(frame.dlc)) {
      if (error) *error = "CANFD 长度必须为 0–8、12、16、20、24、32、48 或 64";
      return false;
    }
  } else {
    if (frame.brs) {
      if (error) *error = "标准 CAN 帧不能启用 BRS 加速";
      return false;
    }
    if (!isValidCanDlc(frame.dlc)) {
      if (error) *error = "CAN 长度必须在 0–8 之间";
      return false;
    }
  }

  const uint8_t wireLen = frame.type == FrameType::Remote ? 0 : frame.dlc;
  out.clear();
  out.reserve(8 + wireLen);
  out.push_back(0x5A);
  out.push_back(static_cast<uint8_t>(((frame.channel & 0x01u) << 7) | (wireLen & 0x7Fu)));
  const uint8_t txBits = static_cast<uint8_t>(static_cast<uint8_t>(frame.txMode) & 0x03u);
  const uint8_t chHigh = static_cast<uint8_t>((frame.channel >> 1) & 0x03u);
  const uint8_t byte2 = static_cast<uint8_t>(
      (txBits << 6) | (chHigh << 3) | (frame.format == FrameFormat::Extended ? 0x04u : 0x00u) |
      (frame.type == FrameType::Remote ? 0x02u : 0x00u) | (frame.brs ? 0x01u : 0x00u));
  out.push_back(byte2);

  uint32_t idWord = frame.id & maxId;
  if (frame.protocol == Protocol::CanFd) idWord |= 0x80000000u;
  uint8_t idBytes[4];
  writeU32Be(idBytes, idWord);
  out.insert(out.end(), idBytes, idBytes + 4);
  if (wireLen > 0) out.insert(out.end(), frame.data.begin(), frame.data.begin() + wireLen);
  out.push_back(0xA5);
  return true;
}

namespace {

uint8_t xorBytes(const uint8_t* data, size_t len) {
  uint8_t x = 0;
  for (size_t i = 0; i < len; ++i) x ^= data[i];
  return x;
}

}  // namespace

bool decodeHeartbeat(const uint8_t* data, size_t len, Heartbeat& out) {
  if (!data) return false;
  const bool hb12V10 =
      (len == kHeartbeat12Bytes && data[0] == 0x5A && data[1] == 0xFF && data[16] == 0xA5);
  const bool hb12V11 = (len == kHeartbeat12V11Bytes && data[0] == 0x5A && data[1] == 0xFF &&
                        data[17] == 0xA5 && data[16] == xorBytes(data, 16));
  if (hb12V10 || hb12V11) {
    out = Heartbeat{};
    out.channelCount = 2;
    out.channels[0].txRateFps = readU16Be(&data[2]);
    out.channels[0].rxRateFps = readU16Be(&data[4]);
    out.channels[1].txRateFps = readU16Be(&data[6]);
    out.channels[1].rxRateFps = readU16Be(&data[8]);
    const uint8_t st = data[10];
    out.bufStatus = data[11];
    out.hasOpenFlags = (st & 0x30u) != 0;
    out.isProtocolV11 = hb12V11;
    out.channels[0].open = (st & 0x20u) != 0;
    out.channels[1].open = (st & 0x10u) != 0;
    out.channels[0].busState = static_cast<BusState>((st >> 2) & 0x03u);
    out.channels[1].busState = static_cast<BusState>(st & 0x03u);
    out.channels[0].txErrorCount = data[12];
    out.channels[0].rxErrorCount = data[13];
    out.channels[1].txErrorCount = data[14];
    out.channels[1].rxErrorCount = data[15];
    return true;
  }
  const bool hb4V10 =
      (len == kHeartbeat4Bytes && data[0] == 0x5A && data[1] == 0xFE && data[31] == 0xA5);
  const bool hb4V11 = (len == kHeartbeat4V11Bytes && data[0] == 0x5A && data[1] == 0xFE &&
                       data[32] == 0xA5 && data[31] == xorBytes(data, 31));
  if (hb4V10 || hb4V11) {
    out = Heartbeat{};
    out.channelCount = 4;
    for (size_t ch = 0; ch < 4; ++ch) {
      out.channels[ch].txRateFps = readU16Be(&data[2 + ch * 4]);
      out.channels[ch].rxRateFps = readU16Be(&data[4 + ch * 4]);
    }
    const uint8_t st01 = data[18];
    const uint8_t st23 = data[19];
    out.bufStatus = data[20];
    out.hasOpenFlags = ((st01 | st23) & 0x30u) != 0;
    out.isProtocolV11 = hb4V11;
    out.channels[0].open = (st01 & 0x20u) != 0;
    out.channels[1].open = (st01 & 0x10u) != 0;
    out.channels[0].busState = static_cast<BusState>((st01 >> 2) & 0x03u);
    out.channels[1].busState = static_cast<BusState>(st01 & 0x03u);
    out.channels[2].open = (st23 & 0x20u) != 0;
    out.channels[3].open = (st23 & 0x10u) != 0;
    out.channels[2].busState = static_cast<BusState>((st23 >> 2) & 0x03u);
    out.channels[3].busState = static_cast<BusState>(st23 & 0x03u);
    for (size_t ch = 0; ch < 4; ++ch) {
      out.channels[ch].txErrorCount = data[22 + ch * 2];
      out.channels[ch].rxErrorCount = data[23 + ch * 2];
    }
    return true;
  }
  return false;
}

void StreamParser::reset() {
  buf_.clear();
  droppedBytes_ = 0;
}

void StreamParser::feed(const uint8_t* data, size_t len, std::vector<ParsedPacket>& out) {
  if (data && len > 0) {
    if (buf_.size() + len > kMaxBufferBytes) {
      const size_t keep = len >= kMaxBufferBytes ? 0 : kMaxBufferBytes - len;
      if (buf_.size() > keep) {
        const size_t drop = buf_.size() - keep;
        droppedBytes_ += drop;
        buf_.erase(buf_.begin(), buf_.begin() + static_cast<ptrdiff_t>(drop));
      }
      if (len > kMaxBufferBytes) {
        droppedBytes_ += len - kMaxBufferBytes;
        data += (len - kMaxBufferBytes);
        len = kMaxBufferBytes;
      }
    }
    buf_.insert(buf_.end(), data, data + len);
  }

  size_t pos = 0;
  while (pos < buf_.size()) {
    const uint8_t b0 = buf_[pos];
    if (b0 == 0x49) {
      if (pos + 1 >= buf_.size()) break;
      if (buf_[pos + 1] != 0x3B) {
        ++pos;
        ++droppedBytes_;
        continue;
      }
      if (pos + 2 >= buf_.size()) break;
      const uint8_t op = buf_[pos + 2];
      if (op >= 0x40 && op <= 0x44) {
        if (pos + kConfigFrameBytes > buf_.size()) break;
        ConfigPacket cfg{};
        if (decodeConfigPacket(buf_.data() + pos, kConfigFrameBytes, cfg)) {
          ParsedPacket pkt;
          pkt.kind = ParsedPacket::Kind::Config;
          pkt.config = cfg;
          out.push_back(std::move(pkt));
          pos += kConfigFrameBytes;
          continue;
        }
        ++pos;
        ++droppedBytes_;
        continue;
      }
      if (op == 0x30 || op == 0x32) {
        constexpr size_t kBaudResetFrameBytes = 19;
        if (pos + kBaudResetFrameBytes > buf_.size()) break;
        if (buf_[pos + 17] == 0x45 && buf_[pos + 18] == 0x2E) {
          pos += kBaudResetFrameBytes;
          continue;
        }
        ++pos;
        ++droppedBytes_;
        continue;
      }
      if (pos + kDevConfigAckBytes > buf_.size()) break;
      const bool looksLike533Header =
          (buf_[pos + 5] == 0x20 && buf_[pos + 6] == 0x00) ||
          (buf_[pos + 5] == 0x02 && buf_[pos + 6] == 0x00) ||
          (buf_[pos + 5] == 0x00 && buf_[pos + 6] == 0x02);
      const bool has11End = (buf_[pos + 9] == 0x45 && buf_[pos + 10] == 0x2E);
      const bool has533InBuffer = (pos + kDevConfigFrameBytes <= buf_.size() &&
                                   buf_[pos + 531] == 0x45 && buf_[pos + 532] == 0x2E);
      const bool prefer533Over11 =
          has533InBuffer &&
          (op == 0x00 ||
           readU16Be(buf_.data() + pos + 529) == modbusCrc16(buf_.data() + pos, 529));
      if (has11End && !prefer533Over11) {
        ParsedPacket pkt;
        pkt.kind = ParsedPacket::Kind::DevConfigAck;
        pkt.devAck.op = op;
        std::memcpy(pkt.devAck.raw.data(), buf_.data() + pos, kDevConfigAckBytes);
        out.push_back(std::move(pkt));
        pos += kDevConfigAckBytes;
        continue;
      }
      if (has533InBuffer || looksLike533Header || op == 0x00 || op == 0x01 || op == 0x02 ||
          op == 0x80 || op == 0x81) {
        if (pos + kDevConfigFrameBytes > buf_.size()) break;
        if (buf_[pos + 531] == 0x45 && buf_[pos + 532] == 0x2E) {
          ParsedPacket pkt;
          pkt.kind = ParsedPacket::Kind::DevConfigPage;
          pkt.devPage.op = op;
          pkt.devPage.page = readU16Be(buf_.data() + pos + 3);
          std::memcpy(pkt.devPage.payload.data(), buf_.data() + pos + 7, kDevPagePayloadBytes);
          pkt.devPage.crc16 = readU16Be(buf_.data() + pos + 529);
          pkt.devPage.crcValid =
              (pkt.devPage.crc16 == modbusCrc16(buf_.data() + pos, 529));
          out.push_back(std::move(pkt));
          pos += kDevConfigFrameBytes;
          continue;
        }
      }
      ++pos;
      ++droppedBytes_;
      continue;
    }

    if (b0 == 0x5A) {
      if (pos + 1 >= buf_.size()) break;
      const uint8_t b1 = buf_[pos + 1];
      if (b1 == 0xFF || b1 == 0xFE) {
        const size_t lenV10 = (b1 == 0xFF) ? kHeartbeat12Bytes : kHeartbeat4Bytes;
        const size_t lenV11 = (b1 == 0xFF) ? kHeartbeat12V11Bytes : kHeartbeat4V11Bytes;
        Heartbeat hb{};
        size_t consumed = 0;
        if (protocolVer_ == 1) {
          if (pos + lenV11 <= buf_.size() && decodeHeartbeat(buf_.data() + pos, lenV11, hb)) {
            consumed = lenV11;
          } else if (pos + lenV10 <= buf_.size() &&
                     xorBytes(buf_.data() + pos, lenV10 - 1) != 0xA5 &&
                     decodeHeartbeat(buf_.data() + pos, lenV10, hb)) {
            consumed = lenV10;
          } else if (pos + lenV11 > buf_.size()) {
            break;
          }
        } else if (protocolVer_ == 0) {
          if (pos + lenV10 > buf_.size()) break;
          if (decodeHeartbeat(buf_.data() + pos, lenV10, hb)) {
            consumed = lenV10;
          } else {
            if (pos + lenV11 > buf_.size()) break;
            if (decodeHeartbeat(buf_.data() + pos, lenV11, hb)) consumed = lenV11;
          }
        } else {
          if (pos + lenV11 <= buf_.size() && decodeHeartbeat(buf_.data() + pos, lenV11, hb)) {
            consumed = lenV11;
          } else if (pos + lenV10 <= buf_.size() && decodeHeartbeat(buf_.data() + pos, lenV10, hb)) {
            consumed = lenV10;
          } else if (pos + lenV11 > buf_.size()) {
            break;
          }
        }
        if (consumed > 0) {
          ParsedPacket pkt;
          pkt.kind = ParsedPacket::Kind::Heartbeat;
          pkt.heartbeat = hb;
          out.push_back(std::move(pkt));
          pos += consumed;
          continue;
        }
        ++pos;
        ++droppedBytes_;
        continue;
      }

      // Data frame: need at least 8 bytes (header + 4B ID + tail).
      if (pos + 8 > buf_.size()) break;
      const uint8_t dlc = b1 & 0x7Fu;
      const uint8_t b2 = buf_[pos + 2];
      const uint32_t idWord = readU32Be(buf_.data() + pos + 3);
      const bool isFd = (idWord & 0x80000000u) != 0;
      const bool isExt = (b2 & 0x04u) != 0;
      const bool isRtr = (b2 & 0x02u) != 0;
      const bool validDlc = isFd ? isValidCanFdDlc(dlc) : isValidCanDlc(dlc);
      if (!validDlc || (isFd && isRtr)) {
        ++pos;
        ++droppedBytes_;
        continue;
      }

      size_t payloadLen = dlc;
      if (isRtr && dlc > 0) {
        // Accept both 0-byte wire payload and dlc-byte wire payload for remote frames.
        if (buf_[pos + 7] == 0xA5) {
          payloadLen = 0;
        } else if (pos + 8 + dlc > buf_.size()) {
          break;
        } else if (buf_[pos + 7 + dlc] == 0xA5) {
          payloadLen = dlc;
        } else {
          ++pos;
          ++droppedBytes_;
          continue;
        }
      } else {
        if (pos + 8 + payloadLen > buf_.size()) break;
        if (buf_[pos + 7 + payloadLen] != 0xA5) {
          ++pos;
          ++droppedBytes_;
          continue;
        }
      }

      CanFrame f;
      f.channel = static_cast<uint8_t>(((b2 >> 3) & 0x03u) << 1 | ((b1 >> 7) & 0x01u));
      f.txMode = static_cast<TransmitMode>((b2 >> 6) & 0x03u);
      f.format = isExt ? FrameFormat::Extended : FrameFormat::Standard;
      f.type = isRtr ? FrameType::Remote : FrameType::Data;
      f.protocol = isFd ? Protocol::CanFd : Protocol::Can;
      f.brs = isFd && ((b2 & 0x01u) != 0);
      f.id = idWord & (isExt ? 0x1FFFFFFFu : 0x7FFu);
      f.dlc = dlc;
      if (!isRtr && payloadLen > 0) {
        std::memcpy(f.data.data(), buf_.data() + pos + 7, payloadLen);
      }
      ParsedPacket pkt;
      pkt.kind = ParsedPacket::Kind::CanFrame;
      pkt.frame = f;
      out.push_back(std::move(pkt));
      pos += 8 + payloadLen;
      continue;
    }

    ++pos;
    ++droppedBytes_;
  }

  if (pos > 0) buf_.erase(buf_.begin(), buf_.begin() + static_cast<ptrdiff_t>(pos));
}

double BusLoadEstimator::estimateFrameDurationUs(const CanFrame& f, uint32_t arbBaud,
                                                 uint32_t dataBaud) {
  if (arbBaud == 0) return 0.0;
  const bool ext = f.format == FrameFormat::Extended;
  const double arbSec = 1e6 / static_cast<double>(arbBaud);
  if (f.protocol == Protocol::Can) {
    // Classic CAN: SOF(1) + ID(11/29) + ctrl + CRC(15+1) + ACK(2) + EOF(7) + IFS(3)
    const double baseBits = ext ? 67.0 : 47.0;
    const double payloadBits = f.type == FrameType::Remote ? 0.0 : static_cast<double>(f.dlc) * 8.0;
    return (baseBits + payloadBits) * 1.15 * arbSec;
  }
  const uint32_t effDataBaud = (f.brs && dataBaud > 0) ? dataBaud : arbBaud;
  const double dataSec = 1e6 / static_cast<double>(effDataBaud);
  // CANFD: arb phase (SOF + ID + FDF/res/BRS) + data phase (ESI + DLC + payload + stuffed CRC + Del) + arb ACK/EOF/IFS
  const double arbBits = (ext ? 39.0 : 20.0) + 12.0;  // header arb + ACK/EOF/IFS
  const double crcBits = f.dlc <= 16 ? 27.0 : 32.0;
  const double dataBits = 5.0 + static_cast<double>(f.dlc) * 8.0 + crcBits;
  return (arbBits * 1.15 * arbSec) + (dataBits * 1.15 * dataSec);
}

void BusLoadEstimator::prune(uint8_t channel, int64_t monoUs) {
  if (channel >= samples_.size()) return;
  auto& q = samples_[channel];
  const int64_t cutoff = monoUs - 1'000'000;
  while (!q.empty() && q.front().monoUs < cutoff) q.pop_front();
}

void BusLoadEstimator::record(uint8_t channel, const CanFrame& f, bool isTx, uint32_t arbBaud,
                              uint32_t dataBaud, int64_t monoUs) {
  if (channel >= samples_.size()) return;
  prune(channel, monoUs);
  auto& q = samples_[channel];
  if (q.size() >= 32768) q.pop_front();
  q.push_back(Sample{monoUs, estimateFrameDurationUs(f, arbBaud, dataBaud), isTx});
}

BusLoadEstimator::Stats BusLoadEstimator::query(uint8_t channel, int64_t monoUs) {
  Stats st;
  if (channel >= samples_.size()) return st;
  prune(channel, monoUs);
  double totalUs = 0.0;
  uint32_t tx = 0;
  uint32_t rx = 0;
  for (const Sample& s : samples_[channel]) {
    totalUs += s.durationUs;
    if (s.isTx) ++tx;
    else ++rx;
  }
  st.busLoadPct = std::clamp(totalUs / 10000.0, 0.0, 100.0);  // totalUs / 1_000_000 * 100
  st.txFps = static_cast<uint16_t>(std::min<uint32_t>(tx, 65535u));
  st.rxFps = static_cast<uint16_t>(std::min<uint32_t>(rx, 65535u));
  return st;
}

void BusLoadEstimator::clear(uint8_t channel) {
  if (channel < samples_.size()) samples_[channel].clear();
}

void BusLoadEstimator::clearAll() {
  for (auto& q : samples_) q.clear();
}

}  // namespace edt::zqwl
