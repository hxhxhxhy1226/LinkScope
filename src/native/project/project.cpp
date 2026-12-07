#include "project/project.h"

#include <algorithm>
#include <initializer_list>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "core/bytes.h"
#include "core/strings.h"
#include "protocol/zqwl_canfd.h"

namespace edt::project {

// ------------------------------------------------------------ enum strings ----

const char* toString(ChannelType t) {
  switch (t) {
    case ChannelType::Serial: return "serial";
    case ChannelType::TcpClient: return "tcpClient";
    case ChannelType::TcpServer: return "tcpServer";
    case ChannelType::Udp: return "udp";
    case ChannelType::JLinkRtt: return "jlinkRtt";
    case ChannelType::CanFd: return "canFd";
  }
  return "serial";
}

std::optional<ChannelType> channelTypeFromString(std::string_view s) {
  for (ChannelType t : {ChannelType::Serial, ChannelType::TcpClient, ChannelType::TcpServer,
                        ChannelType::Udp, ChannelType::JLinkRtt, ChannelType::CanFd}) {
    if (s == toString(t)) return t;
  }
  return std::nullopt;
}

const char* toString(Parity p) {
  switch (p) {
    case Parity::None: return "none";
    case Parity::Odd: return "odd";
    case Parity::Even: return "even";
    case Parity::Mark: return "mark";
    case Parity::Space: return "space";
  }
  return "none";
}

const char* toString(FlowControl f) {
  switch (f) {
    case FlowControl::None: return "none";
    case FlowControl::Hardware: return "hardware";
    case FlowControl::Software: return "software";
  }
  return "none";
}

double stopBitsValue(StopBits s) {
  switch (s) {
    case StopBits::One: return 1.0;
    case StopBits::OnePointFive: return 1.5;
    case StopBits::Two: return 2.0;
  }
  return 1.0;
}

double bitsPerCharacter(const SerialSettings& s) {
  return 1.0 + s.dataBits + (s.parity == Parity::None ? 0.0 : 1.0) + stopBitsValue(s.stopBits);
}

ChannelType typeOf(const ChannelSettings& s) { return static_cast<ChannelType>(s.index()); }

const char* toString(PresetEncoding e) {
  switch (e) {
    case PresetEncoding::Hex: return "hex";
    case PresetEncoding::Base64: return "base64";
    case PresetEncoding::Text: return "text";
  }
  return "hex";
}

const char* toString(FilterDirection d) {
  switch (d) {
    case FilterDirection::Rx: return "rx";
    case FilterDirection::Tx: return "tx";
    case FilterDirection::Both: return "both";
  }
  return "both";
}

const char* toString(ParserProtocol p) { return p == ParserProtocol::ModbusTcp ? "modbusTcp" : "modbusRtu"; }

const Channel* Project::findChannel(std::string_view id) const {
  for (const Channel& c : channels) {
    if (c.id == id) return &c;
  }
  return nullptr;
}

Channel* Project::findChannel(std::string_view id) {
  return const_cast<Channel*>(std::as_const(*this).findChannel(id));
}

const Parser* Project::parserFor(std::string_view channelId) const {
  for (const Parser& p : parsers) {
    if (p.channelId == channelId) return &p;
  }
  return nullptr;
}

// --------------------------------------------------------- address literals ----

namespace {

bool isDigit(char c) { return c >= '0' && c <= '9'; }

bool isAsciiAlnum(char c) { return isDigit(c) || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }

bool isHexDigit(char c) { return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

// Dotted quad: exactly four decimal parts 0..255 without leading zeros.
bool isIpv4(std::string_view s) {
  int parts = 0;
  size_t i = 0;
  while (true) {
    const size_t start = i;
    int value = 0;
    while (i < s.size() && i - start < 3 && isDigit(s[i])) {
      value = value * 10 + (s[i] - '0');
      ++i;
    }
    const size_t len = i - start;
    if (len == 0 || value > 255 || (len > 1 && s[start] == '0')) return false;
    ++parts;
    if (i == s.size()) return parts == 4;
    if (s[i] != '.' || parts == 4) return false;
    ++i;
  }
}

// Colon-separated groups of 1..4 hex digits; an empty view has no groups. With v4Tail
// the last group may be a dotted quad, which counts as two groups.
bool hexGroups(std::string_view s, bool v4Tail, int& groups) {
  groups = 0;
  if (s.empty()) return true;
  size_t start = 0;
  while (true) {
    const size_t colon = s.find(':', start);
    const bool last = colon == std::string_view::npos;
    const std::string_view group = s.substr(start, last ? std::string_view::npos : colon - start);
    if (last && v4Tail && group.find('.') != std::string_view::npos) {
      if (!isIpv4(group)) return false;
      groups += 2;
      return true;
    }
    if (group.empty() || group.size() > 4) return false;
    for (char c : group) {
      if (!isHexDigit(c)) return false;
    }
    ++groups;
    if (last) return true;
    start = colon + 1;
  }
}

}  // namespace

bool isIpLiteral(std::string_view s) {
  if (isIpv4(s)) return true;
  if (s.find(':') == std::string_view::npos) return false;
  const size_t gap = s.find("::");
  int left = 0;
  int right = 0;
  if (gap == std::string_view::npos) return hexGroups(s, true, left) && left == 8;
  if (s.find("::", gap + 1) != std::string_view::npos) return false;
  return hexGroups(s.substr(0, gap), false, left) && hexGroups(s.substr(gap + 2), true, right) &&
         left + right <= 7;
}

bool isHostName(std::string_view s) {
  if (isIpLiteral(s)) return true;
  if (s.empty() || s.size() > 253) return false;
  size_t start = 0;
  while (true) {
    const size_t dot = s.find('.', start);
    const size_t end = dot == std::string_view::npos ? s.size() : dot;
    const size_t len = end - start;
    if (len == 0 || len > 63 || s[start] == '-' || s[end - 1] == '-') return false;
    for (size_t i = start; i < end; ++i) {
      const char c = s[i];
      const bool ok = isAsciiAlnum(c) || c == '-' || c == '_';
      if (!ok) return false;
    }
    if (dot == std::string_view::npos) return true;
    start = dot + 1;
  }
}

// --------------------------------------------------------------- validation ----

namespace {

struct Failure {
  ValidationError error;
};

[[noreturn]] void fail(std::string path, std::string message) {
  throw Failure{ValidationError{std::move(path), std::move(message)}};
}

std::string member(const std::string& base, std::string_view name) {
  std::string s = base;
  if (!s.empty()) s += '.';
  s.append(name.data(), name.size());
  return s;
}

std::string element(const std::string& base, size_t index) {
  return base + "[" + std::to_string(index) + "]";
}

std::string quoted(const std::string& s) { return "“" + s + "”"; }

// A JSON object being read, with its document path.
struct Obj {
  const Json& j;
  std::string path;

  std::string at(std::string_view name) const { return member(path, name); }

  const Json& req(const char* name) const {
    auto it = j.find(name);
    if (it == j.end()) fail(at(name), "缺少必填字段");
    return *it;
  }

  // Absent and null both read as "not set" for the legacy optional references.
  const Json* opt(const char* name) const {
    auto it = j.find(name);
    return it == j.end() || it->is_null() ? nullptr : &*it;
  }
  // New typed settings distinguish omission (default) from an invalid present null.
  const Json* present(const char* name) const {
    auto it = j.find(name);
    return it == j.end() ? nullptr : &*it;
  }

  void allow(std::initializer_list<std::string_view> names) const {
    for (auto it = j.begin(); it != j.end(); ++it) {
      if (std::find(names.begin(), names.end(), std::string_view(it.key())) == names.end()) {
        fail(at(it.key()), "未知字段");
      }
    }
  }
};

Obj asObject(const Json& j, const std::string& path) {
  if (!j.is_object()) fail(path, "应为对象");
  return Obj{j, path};
}

const std::string& readString(const Json& j, const std::string& path) {
  if (!j.is_string()) fail(path, "应为字符串");
  const std::string& s = j.get_ref<const std::string&>();
  if (!str::isValidUtf8(s)) fail(path, "不是有效的 UTF-8 文本");
  return s;
}

// Integers only: 1.0, "1" and true are rejected.
int64_t readInt(const Json& j, const std::string& path, int64_t lo, int64_t hi) {
  if (!j.is_number_integer()) fail(path, "应为整数");
  bool inRange = false;
  int64_t v = 0;
  if (j.is_number_unsigned()) {
    const uint64_t u = j.get<uint64_t>();
    inRange = hi >= 0 && u <= static_cast<uint64_t>(hi) && static_cast<int64_t>(u) >= lo;
    if (inRange) v = static_cast<int64_t>(u);
  } else {
    v = j.get<int64_t>();
    inRange = v >= lo && v <= hi;
  }
  if (!inRange) fail(path, "应在 " + std::to_string(lo) + " 到 " + std::to_string(hi) + " 之间");
  return v;
}

int64_t intMember(const Obj& o, const char* name, int64_t lo, int64_t hi) {
  return readInt(o.req(name), o.at(name), lo, hi);
}

void checkId(const std::string& s, const std::string& path) {
  if (s.empty()) fail(path, "不能为空");
  if (str::utf8Length(s) > 128) fail(path, "不能超过 128 个字符");
  for (unsigned char c : s) {
    if (c < 0x20 || c == 0x7F) fail(path, "不能包含控制字符");
    if (c == '/') fail(path, "不能包含字符 /");
  }
}

std::string readId(const Obj& o, const char* name) {
  const std::string path = o.at(name);
  std::string s = readString(o.req(name), path);
  checkId(s, path);
  return s;
}

std::string readName(const Json& j, const std::string& path) {
  std::string s = readString(j, path);
  if (str::utf8Length(s) > 200) fail(path, "不能超过 200 个字符");
  return s;
}

template <typename E>
struct Choice {
  const char* text;
  E value;
};

template <typename E, size_t N>
E readChoice(const Obj& o, const char* name, const Choice<E> (&choices)[N], const char* expected) {
  const Json& j = o.req(name);
  if (j.is_string()) {
    const std::string& s = j.get_ref<const std::string&>();
    for (const Choice<E>& c : choices) {
      if (s == c.text) return c.value;
    }
  }
  fail(o.at(name), std::string("应为 ") + expected);
}

constexpr Choice<Parity> kParities[] = {{"none", Parity::None},
                                        {"odd", Parity::Odd},
                                        {"even", Parity::Even},
                                        {"mark", Parity::Mark},
                                        {"space", Parity::Space}};
constexpr Choice<FlowControl> kFlows[] = {
    {"none", FlowControl::None}, {"hardware", FlowControl::Hardware}, {"software", FlowControl::Software}};
constexpr Choice<PresetEncoding> kEncodings[] = {
    {"hex", PresetEncoding::Hex}, {"base64", PresetEncoding::Base64}, {"text", PresetEncoding::Text}};
constexpr Choice<FilterDirection> kDirections[] = {
    {"rx", FilterDirection::Rx}, {"tx", FilterDirection::Tx}, {"both", FilterDirection::Both}};
constexpr Choice<ParserProtocol> kProtocols[] = {{"modbusRtu", ParserProtocol::ModbusRtu},
                                                 {"modbusTcp", ParserProtocol::ModbusTcp}};

// Optional channel reference: absent or null means "not bound". "" is rejected so that a
// typo does not silently unbind; existence is checked later in crossCheck().
std::string optionalRef(const Obj& o, const char* name) {
  const Json* j = o.opt(name);
  if (j == nullptr) return {};
  std::string s = readString(*j, o.at(name));
  if (s.empty()) fail(o.at(name), "不能为空字符串；不绑定通道时请省略该字段或设为 null");
  return s;
}

// ----------------------------------------------------------------- settings ----

bool isComPortName(const std::string& s) {
  if (s.size() < 4 || s.size() > 7 || s.compare(0, 3, "COM") != 0) return false;
  if (s[3] < '1' || s[3] > '9') return false;
  for (size_t i = 4; i < s.size(); ++i) {
    if (!isDigit(s[i])) return false;
  }
  return true;
}

std::string readHost(const Json& j, const std::string& path) {
  std::string s = readString(j, path);
  if (s.empty()) fail(path, "不能为空");
  if (s.size() > 253) fail(path, "不能超过 253 个字符");
  if (!isHostName(s)) fail(path, "不是有效的主机名或 IP 地址");
  return s;
}

std::string readIp(const Obj& o, const char* name) {
  const std::string path = o.at(name);
  std::string s = readString(o.req(name), path);
  if (!isIpLiteral(s)) fail(path, "应为 IP 地址，如 127.0.0.1、0.0.0.0 或 ::");
  return s;
}

SerialSettings parseSerial(const Obj& o) {
  o.allow({"portName", "baudRate", "dataBits", "parity", "stopBits", "flowControl"});
  SerialSettings s;
  s.portName = readString(o.req("portName"), o.at("portName"));
  if (!isComPortName(s.portName)) fail(o.at("portName"), "应为 COM1 到 COM9999（大写 COM，数字不以 0 开头）");
  s.baudRate = static_cast<uint32_t>(intMember(o, "baudRate", 1, 2147483647));
  s.dataBits = static_cast<int>(intMember(o, "dataBits", 5, 8));
  s.parity = readChoice(o, "parity", kParities, "none、odd、even、mark 或 space");
  const Json& stop = o.req("stopBits");
  const double sb = stop.is_number() ? stop.get<double>() : 0.0;
  if (sb == 1.0) {
    s.stopBits = StopBits::One;
  } else if (sb == 1.5) {
    s.stopBits = StopBits::OnePointFive;
  } else if (sb == 2.0) {
    s.stopBits = StopBits::Two;
  } else {
    fail(o.at("stopBits"), "应为数字 1、1.5 或 2");
  }
  s.flowControl = readChoice(o, "flowControl", kFlows, "none、hardware 或 software");
  if (s.dataBits == 5 && s.stopBits == StopBits::Two) fail(o.at("stopBits"), "5 位数据位不能使用 2 位停止位");
  if (s.dataBits > 5 && s.stopBits == StopBits::OnePointFive) {
    fail(o.at("stopBits"), "1.5 位停止位只能用于 5 位数据位");
  }
  return s;
}

TcpClientSettings parseTcpClient(const Obj& o) {
  o.allow({"host", "port", "connectTimeoutMs"});
  TcpClientSettings s;
  s.host = readHost(o.req("host"), o.at("host"));
  s.port = static_cast<uint16_t>(intMember(o, "port", 1, 65535));
  s.connectTimeoutMs = static_cast<uint32_t>(intMember(o, "connectTimeoutMs", 1, 60000));
  return s;
}

TcpServerSettings parseTcpServer(const Obj& o) {
  o.allow({"localAddress", "localPort"});
  TcpServerSettings s;
  s.localAddress = readIp(o, "localAddress");
  s.localPort = static_cast<uint16_t>(intMember(o, "localPort", 0, 65535));
  return s;
}

UdpSettings parseUdp(const Obj& o) {
  o.allow({"localAddress", "localPort", "remoteAddress", "remotePort"});
  UdpSettings s;
  s.localAddress = readIp(o, "localAddress");
  s.localPort = static_cast<uint16_t>(intMember(o, "localPort", 0, 65535));
  bool hasAddress = false;
  bool hasPort = false;
  if (const Json* a = o.opt("remoteAddress")) {
    if (!readString(*a, o.at("remoteAddress")).empty()) {
      s.remoteAddress = readHost(*a, o.at("remoteAddress"));
      hasAddress = true;
    }
  }
  if (const Json* port = o.opt("remotePort")) {
    s.remotePort = static_cast<uint16_t>(readInt(*port, o.at("remotePort"), 1, 65535));
    hasPort = true;
  }
  if (hasAddress && !hasPort) fail(o.at("remotePort"), "设置远端地址时必须同时设置远端端口");
  if (hasPort && !hasAddress) fail(o.at("remoteAddress"), "设置远端端口时必须同时设置远端地址");
  return s;
}

bool isHexToken32(std::string_view tok, bool nonZero = false) {
  if (tok.size() < 3 || tok.size() > 10 || tok[0] != '0' || (tok[1] != 'x' && tok[1] != 'X')) return false;
  bool anyNonZero = false;
  for (size_t i = 2; i < tok.size(); ++i) {
    if (!isHexDigit(tok[i])) return false;
    if (tok[i] != '0') anyNonZero = true;
  }
  return !nonZero || anyNonZero;
}

bool isValidRttAddressSpec(std::string_view s) {
  if (s.empty() || s.size() > 32) return false;
  const size_t sp = s.find(' ');
  if (sp == std::string_view::npos) return isHexToken32(s, false);
  return isHexToken32(s.substr(0, sp), false) && isHexToken32(s.substr(sp + 1), true);
}

JLinkRttSettings parseJLinkRtt(const Obj& o) {
  JLinkRttSettings s;
  s.mode = readString(o.req("mode"), o.at("mode"));
  if (s.mode == "bridge") {
    o.allow({"mode", "host", "port", "rttAddress", "connectTimeoutMs"});
    s.host = readHost(o.req("host"), o.at("host"));
    s.port = static_cast<uint16_t>(intMember(o, "port", 1, 65535));
  } else if (s.mode == "usb") {
    o.allow({"mode", "device", "interface", "speedKHz", "serialNumber", "rttAddress", "connectTimeoutMs"});
    s.device = readString(o.req("device"), o.at("device"));
    const auto isDeviceChar = [](char c) { return isAsciiAlnum(c) || c == '_' || c == '.' || c == '+' || c == '-'; };
    if (s.device.empty() || s.device.size() > 128 || !isAsciiAlnum(s.device.front()) ||
        !std::all_of(s.device.begin(), s.device.end(), isDeviceChar)) {
      fail(o.at("device"), "应为 1–128 个字符的 SEGGER 芯片型号，以字母或数字开头，只可含英文字母、数字、_、.、+、-");
    }
    s.targetInterface = readString(o.req("interface"), o.at("interface"));
    if (s.targetInterface != "SWD" && s.targetInterface != "JTAG") fail(o.at("interface"), "应为 SWD 或 JTAG");
    s.speedKHz = static_cast<uint32_t>(intMember(o, "speedKHz", 1, 100000));
    if (auto it = o.j.find("serialNumber"); it != o.j.end()) {
      s.serialNumber = readString(*it, o.at("serialNumber"));
      // Equal-length decimal strings compare by numeric value. Keep leading zeroes in the file.
      const std::string& n = s.serialNumber;
      if (n.empty() || n.size() > 10 || !std::all_of(n.begin(), n.end(), isDigit) ||
          n.find_first_not_of('0') == std::string::npos || (n.size() == 10 && n > "4294967295")) {
        fail(o.at("serialNumber"), "应为 1–10 位十进制数字字符串，数值在 1 到 4294967295 之间");
      }
    }
  } else {
    fail(o.at("mode"), "应为 usb 或 bridge");
  }
  if (auto it = o.j.find("rttAddress"); it != o.j.end() && !it->is_null()) {
    s.rttAddress = readString(*it, o.at("rttAddress"));
    if (!isValidRttAddressSpec(s.rttAddress)) {
      fail(o.at("rttAddress"), "应为 0x 开头的十六进制控制块地址（如 0x20000400）或搜索区间（如 0x20000000 0x20000）");
    }
  }
  s.connectTimeoutMs = static_cast<uint32_t>(intMember(o, "connectTimeoutMs", 1, 60000));
  return s;
}

bool readBool(const Json& j, const std::string& path);

bool isSupportedZlgDeviceType(int64_t t) {
  switch (t) {
    case 3:
    case 4:
    case 41:
    case 42:
    case 43:
    case 200:
    case 201:
      return true;
    default:
      return false;
  }
}

CanBitTimingConfig parseCanBitTiming(const Json& j, const std::string& path) {
  const Obj o = asObject(j, path);
  o.allow({"brp", "tseg1", "tseg2", "sjw"});
  CanBitTimingConfig t;
  t.brp = static_cast<uint16_t>(intMember(o, "brp", 1, 1024));
  t.tseg1 = static_cast<uint8_t>(intMember(o, "tseg1", 1, 16));
  t.tseg2 = static_cast<uint8_t>(intMember(o, "tseg2", 1, 8));
  t.sjw = static_cast<uint8_t>(intMember(o, "sjw", 1, 4));
  if (t.tseg2 < t.sjw) fail(o.at("tseg2"), "TSEG2 不能小于 SJW");
  return t;
}

CanFilterRule parseCanFilterRule(const Json& j, const std::string& path) {
  const Obj o = asObject(j, path);
  o.allow({"enabled", "extended", "acceptId", "mask"});
  CanFilterRule r;
  r.enabled = readBool(o.req("enabled"), o.at("enabled"));
  r.extended = readBool(o.req("extended"), o.at("extended"));
  const int64_t maxId = r.extended ? 0x1FFFFFFFL : 0x7FFL;
  r.acceptId = static_cast<uint32_t>(intMember(o, "acceptId", 0, maxId));
  r.mask = static_cast<uint32_t>(intMember(o, "mask", 0, maxId));
  return r;
}

CanSubChannelConfig parseCanSubChannel(const Json& j, const std::string& path, size_t index,
                                       const std::string& driverMode) {
  const Obj o = asObject(j, path);
  o.allow({"enabled", "protocol", "canfdStandard", "workMode", "arbBaud", "dataBaud", "customBaud",
           "arbTiming", "dataTiming", "customBaudString", "resistanceEnabled", "filterEnabled",
           "filters"});
  CanSubChannelConfig c;
  c.enabled = readBool(o.req("enabled"), o.at("enabled"));
  c.protocol = readString(o.req("protocol"), o.at("protocol"));
  if (c.protocol != "can" && c.protocol != "canfd") fail(o.at("protocol"), "应为 can 或 canfd");
  c.canfdStandard = readString(o.req("canfdStandard"), o.at("canfdStandard"));
  if (c.canfdStandard != "iso" && c.canfdStandard != "nonIso")
    fail(o.at("canfdStandard"), "应为 iso 或 nonIso");
  c.workMode = readString(o.req("workMode"), o.at("workMode"));
  if (c.workMode != "normal" && c.workMode != "listenOnly")
    fail(o.at("workMode"), "应为 normal 或 listenOnly");
  if (driverMode == "native") {
    if (c.canfdStandard == "nonIso")
      fail(o.at("canfdStandard"), "原生串口协议模式仅支持 ISO CANFD，若需 Non-ISO 请切换为 zlgcan DLL 模式");
    if (c.workMode == "listenOnly")
      fail(o.at("workMode"), "原生串口协议模式不支持只听模式，若需只听模式请切换为 zlgcan DLL 模式");
  }

  c.arbBaud = static_cast<uint32_t>(intMember(o, "arbBaud", 1, 10000000));
  if (!zqwl::arbBaudToCode(c.arbBaud))
    fail(o.at("arbBaud"), "仲裁域波特率不在预置列表中（5000–1000000 bps）");
  c.dataBaud = static_cast<uint32_t>(intMember(o, "dataBaud", 1, 10000000));
  if (!zqwl::dataBaudToCode(c.dataBaud))
    fail(o.at("dataBaud"), "数据域波特率不在预置列表中（100000–5000000 bps）");

  c.customBaud = readBool(o.req("customBaud"), o.at("customBaud"));
  if (c.customBaud && index == 3) {
    fail(o.at("customBaud"), "CAN3 仅支持常用波特率码，不支持自定义波特率");
  }
  if (const Json* at = o.present("arbTiming")) {
    c.arbTiming = parseCanBitTiming(*at, o.at("arbTiming"));
  } else if (c.customBaud) {
    fail(o.at("arbTiming"), "缺少必填字段");
  }
  if (const Json* dt = o.present("dataTiming")) {
    c.dataTiming = parseCanBitTiming(*dt, o.at("dataTiming"));
  } else if (c.customBaud) {
    fail(o.at("dataTiming"), "缺少必填字段");
  }
  if (const Json* cbs = o.present("customBaudString")) {
    c.customBaudString = readString(*cbs, o.at("customBaudString"));
    if (c.customBaudString.size() > 128) fail(o.at("customBaudString"), "不能超过 128 个字符");
  }
  if (const Json* res = o.present("resistanceEnabled")) {
    c.resistanceEnabled = readBool(*res, o.at("resistanceEnabled"));
  }
  c.filterEnabled = readBool(o.req("filterEnabled"), o.at("filterEnabled"));
  if (const Json* flt = o.present("filters")) {
    if (!flt->is_array()) fail(o.at("filters"), "应为数组");
    if (flt->size() > zqwl::kMaxFiltersPerChannel)
      fail(o.at("filters"), "每个通道最多支持 14 组硬件滤波器");
    c.filters.reserve(flt->size());
    for (size_t i = 0; i < flt->size(); ++i) {
      c.filters.push_back(parseCanFilterRule((*flt)[i], element(o.at("filters"), i)));
    }
  }
  return c;
}

CanGroupSendItem parseCanGroupSendItem(const Json& j, const std::string& path, uint8_t channelCount) {
  const Obj o = asObject(j, path);
  o.allow({"enabled", "channelIndex", "id", "extended", "remote", "canfd", "brs", "dlc",
           "dataHex", "delayMs"});
  CanGroupSendItem item;
  item.enabled = readBool(o.req("enabled"), o.at("enabled"));
  item.channelIndex = static_cast<uint8_t>(
      intMember(o, "channelIndex", 0, static_cast<int64_t>(channelCount) - 1));
  item.extended = readBool(o.req("extended"), o.at("extended"));
  const int64_t maxId = item.extended ? 0x1FFFFFFFL : 0x7FFL;
  item.id = static_cast<uint32_t>(intMember(o, "id", 0, maxId));
  item.remote = readBool(o.req("remote"), o.at("remote"));
  item.canfd = readBool(o.req("canfd"), o.at("canfd"));
  item.brs = readBool(o.req("brs"), o.at("brs"));
  if (item.canfd && item.remote) fail(o.at("remote"), "CANFD 协议不支持远程帧");
  if (!item.canfd && item.brs) fail(o.at("brs"), "标准 CAN 帧不能启用 BRS 加速");
  item.dlc = static_cast<uint8_t>(intMember(o, "dlc", 0, 64));
  if (item.canfd) {
    if (!zqwl::isValidCanFdDlc(item.dlc))
      fail(o.at("dlc"), "CANFD 长度必须为 0–8、12、16、20、24、32、48 或 64");
  } else if (!zqwl::isValidCanDlc(item.dlc)) {
    fail(o.at("dlc"), "CAN 长度必须在 0–8 之间");
  }
  item.dataHex = readString(o.req("dataHex"), o.at("dataHex"));
  std::string hexErr;
  const auto decoded = bytes::parseHex(item.dataHex, &hexErr);
  if (!decoded) fail(o.at("dataHex"), "无法按 Hex 解码：" + hexErr);
  if (item.remote && !decoded->empty()) fail(o.at("dataHex"), "远程帧不能携带数据");
  if (!item.remote && decoded->size() > item.dlc)
    fail(o.at("dataHex"), "数据字节数不能超过帧长度 DLC");
  item.delayMs = static_cast<uint32_t>(intMember(o, "delayMs", 0, 60000));
  return item;
}

CanGroupSendConfig parseCanGroupSend(const Json& j, const std::string& path, uint8_t channelCount) {
  const Obj o = asObject(j, path);
  o.allow({"periodMs", "repeatCount", "txMode", "items"});
  CanGroupSendConfig cfg;
  if (const Json* v = o.present("periodMs"))
    cfg.periodMs = static_cast<uint32_t>(readInt(*v, o.at("periodMs"), 0, 3600000));
  if (const Json* v = o.present("repeatCount")) {
    const int64_t rc = readInt(*v, o.at("repeatCount"), -1, 10000000);
    if (rc == 0) fail(o.at("repeatCount"), "发送次数须为 -1（持续）或 1 到 10000000");
    cfg.repeatCount = static_cast<int32_t>(rc);
  }
  if (const Json* v = o.present("txMode"))
    cfg.txMode = static_cast<uint8_t>(readInt(*v, o.at("txMode"), 0, 3));
  if (const Json* items = o.present("items")) {
    if (!items->is_array()) fail(o.at("items"), "应为数组");
    if (items->size() > 200) fail(o.at("items"), "组发送条目不能超过 200 条");
    cfg.items.reserve(items->size());
    for (size_t i = 0; i < items->size(); ++i) {
      cfg.items.push_back(
          parseCanGroupSendItem((*items)[i], element(o.at("items"), i), channelCount));
    }
  }
  return cfg;
}

CanFdSettings parseCanFd(const Obj& o) {
  o.allow({"driverMode", "portName", "deviceType", "deviceIndex", "channelCount", "saveToFlash",
           "channels", "groupSend"});
  CanFdSettings s;
  s.driverMode = readString(o.req("driverMode"), o.at("driverMode"));
  if (s.driverMode != "native" && s.driverMode != "zlgcan")
    fail(o.at("driverMode"), "应为 native 或 zlgcan");
  if (const Json* pn = o.present("portName")) {
    s.portName = readString(*pn, o.at("portName"));
    if (!s.portName.empty() && !isComPortName(s.portName))
      fail(o.at("portName"), "应为 COM1 到 COM9999（大写 COM，数字不以 0 开头）");
  }
  if (s.driverMode == "native" && s.portName.empty()) {
    fail(o.at("portName"), o.j.contains("portName") ? "原生串口协议模式必须填写端口名" : "缺少必填字段");
  }
  const int64_t dt = intMember(o, "deviceType", 1, 1000);
  if (!isSupportedZlgDeviceType(dt))
    fail(o.at("deviceType"), "不支持的设备类型（支持 3、4、41、42、43、200、201）");
  s.deviceType = static_cast<uint32_t>(dt);
  s.deviceIndex = static_cast<uint32_t>(intMember(o, "deviceIndex", 0, 15));
  const int64_t chCount = intMember(o, "channelCount", 1, 4);
  if (chCount != 1 && chCount != 2 && chCount != 4)
    fail(o.at("channelCount"), "通道数只能为 1、2 或 4");
  s.channelCount = static_cast<uint8_t>(chCount);
  s.saveToFlash = readBool(o.req("saveToFlash"), o.at("saveToFlash"));

  const Json& chs = o.req("channels");
  if (!chs.is_array()) fail(o.at("channels"), "应为数组");
  if (chs.size() != s.channelCount)
    fail(o.at("channels"), "子通道数量必须等于 channelCount");
  s.channels.clear();
  s.channels.reserve(chs.size());
  for (size_t i = 0; i < chs.size(); ++i) {
    s.channels.push_back(parseCanSubChannel(chs[i], element(o.at("channels"), i), i, s.driverMode));
  }
  if (const Json* gs = o.present("groupSend")) {
    s.groupSend = parseCanGroupSend(*gs, o.at("groupSend"), s.channelCount);
  }
  return s;
}

ChannelSettings parseSettings(ChannelType type, const Json& j, const std::string& path) {
  const Obj o = asObject(j, path);
  switch (type) {
    case ChannelType::Serial: return parseSerial(o);
    case ChannelType::TcpClient: return parseTcpClient(o);
    case ChannelType::TcpServer: return parseTcpServer(o);
    case ChannelType::Udp: return parseUdp(o);
    case ChannelType::JLinkRtt: return parseJLinkRtt(o);
    case ChannelType::CanFd: return parseCanFd(o);
  }
  fail(path, "未知的通道类型");
}

// ----------------------------------------------------------------- entities ----

void parseChannelFields(const Obj& o, bool withId, Channel& c) {
  if (withId) {
    o.allow({"id", "displayName", "type", "settings"});
    c.id = readId(o, "id");
  } else {
    // API bodies also carry expectedRevision; the engine checks it, so it is skipped here.
    o.allow({"displayName", "type", "settings", "expectedRevision"});
  }
  c.displayName = readName(o.req("displayName"), o.at("displayName"));
  const Json& t = o.req("type");
  const std::optional<ChannelType> type =
      t.is_string() ? channelTypeFromString(t.get_ref<const std::string&>()) : std::nullopt;
  if (!type) fail(o.at("type"), "应为 serial、tcpClient、tcpServer、udp、jlinkRtt 或 canFd");
  c.settings = parseSettings(*type, o.req("settings"), o.at("settings"));
}

Channel parseChannel(const Json& j, const std::string& path) {
  Channel c;
  parseChannelFields(asObject(j, path), true, c);
  return c;
}

void checkPresetData(const Preset& p, const std::string& path) {
  size_t size = p.data.size();  // text: sent as its UTF-8 bytes
  std::string error;
  if (p.encoding == PresetEncoding::Hex) {
    const auto decoded = bytes::parseHex(p.data, &error);
    if (!decoded) fail(path, "无法按 Hex 解码：" + error);
    size = decoded->size();
  } else if (p.encoding == PresetEncoding::Base64) {
    const auto decoded = bytes::parseBase64(p.data, &error);
    if (!decoded) fail(path, "无法按 Base64 解码：" + error);
    size = decoded->size();
  }
  if (size > kMaxPresetBytes) {
    fail(path, "解码后为 " + std::to_string(size) + " 字节，超过 1 MiB（1048576 字节）上限");
  }
}

Preset parsePreset(const Json& j, const std::string& path) {
  const Obj o = asObject(j, path);
  o.allow({"id", "name", "encoding", "data", "channelId"});
  Preset p;
  p.id = readId(o, "id");
  p.name = readName(o.req("name"), o.at("name"));
  p.encoding = readChoice(o, "encoding", kEncodings, "hex、base64 或 text");
  p.data = readString(o.req("data"), o.at("data"));
  checkPresetData(p, o.at("data"));
  p.channelId = optionalRef(o, "channelId");
  return p;
}

Filter parseFilter(const Json& j, const std::string& path) {
  const Obj o = asObject(j, path);
  o.allow({"id", "name", "direction", "channelId"});
  Filter f;
  f.id = readId(o, "id");
  f.name = readName(o.req("name"), o.at("name"));
  f.direction = readChoice(o, "direction", kDirections, "rx、tx 或 both");
  f.channelId = optionalRef(o, "channelId");
  return f;
}

Parser parseParser(const Json& j, const std::string& path) {
  const Obj o = asObject(j, path);
  o.allow({"id", "channelId", "protocol"});
  Parser p;
  p.id = readId(o, "id");
  p.channelId = readString(o.req("channelId"), o.at("channelId"));
  if (p.channelId.empty()) fail(o.at("channelId"), "不能为空");
  p.protocol = readChoice(o, "protocol", kProtocols, "modbusRtu 或 modbusTcp");
  return p;
}

UiState parseUiState(const Json& j, const std::string& path) {
  const Obj o = asObject(j, path);
  o.allow({"selectedChannelId"});
  UiState u;
  u.selectedChannelId = optionalRef(o, "selectedChannelId");
  return u;
}

bool readBool(const Json& j, const std::string& path) {
  if (!j.is_boolean()) fail(path, "应为布尔值");
  return j.get<bool>();
}

Json multiSendJson(const MultiSendConfig& cfg) {
  Json ms = Json::object();
  ms["hexMode"] = cfg.hexMode;
  ms["appendNewline"] = cfg.appendNewline;
  ms["appendChecksum"] = cfg.appendChecksum;
  ms["numpadShortcut"] = cfg.numpadShortcut;
  ms["periodMs"] = cfg.periodMs;
  ms["activePage"] = cfg.activePage;
  Json pages = Json::array();
  for (const auto& pg : cfg.pages) {
    Json arr = Json::array();
    for (const MultiSendItem& item : pg) {
      Json it = Json::object();
      it["enabled"] = item.enabled;
      it["name"] = item.name;
      it["data"] = item.data;
      arr.push_back(std::move(it));
    }
    pages.push_back(std::move(arr));
  }
  ms["pages"] = std::move(pages);
  return ms;
}

MultiSendItem parseMultiSendItem(const Json& j, const std::string& path) {
  const Obj o = asObject(j, path);
  o.allow({"enabled", "name", "data"});
  MultiSendItem item;
  if (const Json* en = o.present("enabled")) item.enabled = readBool(*en, o.at("enabled"));
  if (const Json* nm = o.present("name")) {
    item.name = readString(*nm, o.at("name"));
    if (str::utf8Length(item.name) > 100) fail(o.at("name"), "不能超过 100 个字符");
  }
  if (const Json* dt = o.present("data")) {
    item.data = readString(*dt, o.at("data"));
    if (item.data.size() > 65536) fail(o.at("data"), "单条长度不能超过 65536 字节");
  }
  return item;
}

MultiSendConfig parseMultiSend(const Json& j, const std::string& path) {
  const Obj o = asObject(j, path);
  o.allow({"hexMode", "appendNewline", "appendChecksum", "numpadShortcut", "periodMs", "activePage", "pages"});
  MultiSendConfig cfg;
  if (const Json* v = o.present("hexMode")) cfg.hexMode = readBool(*v, o.at("hexMode"));
  if (const Json* v = o.present("appendNewline")) cfg.appendNewline = readBool(*v, o.at("appendNewline"));
  if (const Json* v = o.present("appendChecksum")) cfg.appendChecksum = readBool(*v, o.at("appendChecksum"));
  if (const Json* v = o.present("numpadShortcut")) cfg.numpadShortcut = readBool(*v, o.at("numpadShortcut"));
  if (const Json* v = o.present("periodMs")) cfg.periodMs = static_cast<uint32_t>(readInt(*v, o.at("periodMs"), 10, 3600000));
  if (const Json* v = o.present("activePage")) cfg.activePage = static_cast<uint32_t>(readInt(*v, o.at("activePage"), 0, 19));
  if (const Json* pgs = o.present("pages")) {
    const std::string pagesPath = o.at("pages");
    if (!pgs->is_array()) fail(pagesPath, "应为数组");
    if (pgs->size() > 20) fail(pagesPath, "页数不能超过 20 页");
    cfg.pages.reserve(pgs->size());
    for (size_t pi = 0; pi < pgs->size(); ++pi) {
      const Json& pg = (*pgs)[pi];
      const std::string pagePath = element(pagesPath, pi);
      if (!pg.is_array()) fail(pagePath, "应为数组");
      if (pg.empty() || pg.size() > 10) fail(pagePath, "每页应包含 1 到 10 个槽位");
      std::vector<MultiSendItem> slots;
      slots.reserve(pg.size());
      for (size_t si = 0; si < pg.size(); ++si) {
        slots.push_back(parseMultiSendItem(pg[si], element(pagePath, si)));
      }
      cfg.pages.push_back(std::move(slots));
    }
  }
  if (cfg.pages.empty()) {
    // Only a canonical default empty config can be omitted without losing settings.
    if (cfg.activePage != 0) fail(o.at("activePage"), "空配置页码必须为 0");
    if (!cfg.hexMode) fail(o.at("hexMode"), "非默认设置必须包含至少一页");
    if (cfg.appendNewline) fail(o.at("appendNewline"), "非默认设置必须包含至少一页");
    if (cfg.appendChecksum) fail(o.at("appendChecksum"), "非默认设置必须包含至少一页");
    if (cfg.numpadShortcut) fail(o.at("numpadShortcut"), "非默认设置必须包含至少一页");
    if (cfg.periodMs != 1000) fail(o.at("periodMs"), "非默认设置必须包含至少一页");
  } else if (cfg.activePage >= cfg.pages.size()) {
    fail(o.at("activePage"), "页码超出已有页数");
  }
  return cfg;
}

template <typename T>
std::vector<T> parseList(const Json& j, const std::string& path, T (*parseItem)(const Json&, const std::string&)) {
  if (!j.is_array()) fail(path, "应为数组");
  std::vector<T> items;
  items.reserve(j.size());
  for (size_t i = 0; i < j.size(); ++i) items.push_back(parseItem(j[i], element(path, i)));
  return items;
}

// ------------------------------------------------------------- cross checks ----

template <typename T>
void checkUniqueIds(const std::vector<T>& items, const char* list) {
  std::unordered_set<std::string_view> seen;
  seen.reserve(items.size());
  for (size_t i = 0; i < items.size(); ++i) {
    if (!seen.insert(items[i].id).second) {
      fail(member(element(list, i), "id"), "ID " + quoted(items[i].id) + " 重复");
    }
  }
}

void crossCheck(const Project& p) {
  checkUniqueIds(p.channels, "channels");
  checkUniqueIds(p.presets, "presets");
  checkUniqueIds(p.filters, "filters");
  checkUniqueIds(p.parsers, "parsers");

  std::unordered_map<std::string_view, const Channel*> channels;
  channels.reserve(p.channels.size());
  for (const Channel& c : p.channels) channels.emplace(c.id, &c);
  auto requireChannel = [&](const std::string& id, const std::string& path) -> const Channel* {
    auto it = channels.find(id);
    if (it == channels.end()) fail(path, "通道 " + quoted(id) + " 不存在");
    return it->second;
  };

  for (size_t i = 0; i < p.presets.size(); ++i) {
    const std::string& id = p.presets[i].channelId;
    if (!id.empty()) requireChannel(id, member(element("presets", i), "channelId"));
  }
  for (size_t i = 0; i < p.filters.size(); ++i) {
    const std::string& id = p.filters[i].channelId;
    if (!id.empty()) requireChannel(id, member(element("filters", i), "channelId"));
  }
  std::unordered_map<std::string_view, const Parser*> parserOf;
  for (size_t i = 0; i < p.parsers.size(); ++i) {
    const Parser& parser = p.parsers[i];
    const std::string base = element("parsers", i);
    const Channel* c = requireChannel(parser.channelId, member(base, "channelId"));
    if (parser.protocol == ParserProtocol::ModbusRtu) {
      const auto* serial = std::get_if<SerialSettings>(&c->settings);
      if (serial == nullptr || serial->dataBits != 8) {
        fail(member(base, "protocol"), "modbusRtu 只能绑定 8 位数据位的串口通道");
      }
    } else if (c->type() != ChannelType::TcpClient && c->type() != ChannelType::TcpServer) {
      fail(member(base, "protocol"), "modbusTcp 只能绑定 TCP 客户端或 TCP 服务器通道");
    }
    const auto [it, inserted] = parserOf.emplace(parser.channelId, &parser);
    if (!inserted) {
      fail(member(base, "channelId"), "通道 " + quoted(parser.channelId) + " 已绑定解析 " + quoted(it->second->id) +
                                          "，每个通道最多一个解析");
    }
  }
  if (!p.uiState.selectedChannelId.empty()) requireChannel(p.uiState.selectedChannelId, "uiState.selectedChannelId");
}

}  // namespace

// ------------------------------------------------------------ public parsing ----

std::optional<ValidationError> parseProject(const Json& doc, Project& out) {
  try {
    if (!doc.is_object()) fail("", "工程文件应为 JSON 对象");
    const Obj o{doc, ""};
    // The version comes first so that a newer file reports its version, not the
    // members this program does not know.
    const Json& version = o.req("schemaVersion");
    if (!version.is_number_integer()) fail("schemaVersion", "应为整数 1");
    const bool isOne =
        version.is_number_unsigned() ? version.get<uint64_t>() == 1 : version.get<int64_t>() == 1;
    if (!isOne) fail("schemaVersion", "不支持的工程版本 " + version.dump() + "，本程序只支持版本 1");
    o.allow({"schemaVersion", "projectId", "projectName", "channels", "presets", "filters", "parsers", "multiSend",
             "uiState"});

    Project p;
    p.projectId = readId(o, "projectId");
    // A missing projectName (older v1 files) becomes ""; null is a type error.
    if (auto name = doc.find("projectName"); name != doc.end()) p.projectName = readName(*name, "projectName");
    p.channels = parseList(o.req("channels"), "channels", parseChannel);
    p.presets = parseList(o.req("presets"), "presets", parsePreset);
    p.filters = parseList(o.req("filters"), "filters", parseFilter);
    p.parsers = parseList(o.req("parsers"), "parsers", parseParser);
    if (const Json* ms = o.opt("multiSend")) p.multiSend = parseMultiSend(*ms, "multiSend");
    p.uiState = parseUiState(o.req("uiState"), "uiState");
    crossCheck(p);
    out = std::move(p);
    return std::nullopt;
  } catch (const Failure& f) {
    return f.error;
  }
}

// ------------------------------------------------------------ serialization ----

Json toJson(const ChannelSettings& s) {
  Json j = Json::object();
  if (const auto* serial = std::get_if<SerialSettings>(&s)) {
    j["portName"] = serial->portName;
    j["baudRate"] = serial->baudRate;
    j["dataBits"] = serial->dataBits;
    j["parity"] = toString(serial->parity);
    if (serial->stopBits == StopBits::OnePointFive) {
      j["stopBits"] = 1.5;
    } else {
      j["stopBits"] = serial->stopBits == StopBits::Two ? 2 : 1;
    }
    j["flowControl"] = toString(serial->flowControl);
  } else if (const auto* client = std::get_if<TcpClientSettings>(&s)) {
    j["host"] = client->host;
    j["port"] = client->port;
    j["connectTimeoutMs"] = client->connectTimeoutMs;
  } else if (const auto* server = std::get_if<TcpServerSettings>(&s)) {
    j["localAddress"] = server->localAddress;
    j["localPort"] = server->localPort;
  } else if (const auto* udp = std::get_if<UdpSettings>(&s)) {
    j["localAddress"] = udp->localAddress;
    j["localPort"] = udp->localPort;
    if (udp->hasRemote()) {
      j["remoteAddress"] = udp->remoteAddress;
      j["remotePort"] = udp->remotePort;
    }
  } else if (const auto* rtt = std::get_if<JLinkRttSettings>(&s)) {
    j["mode"] = rtt->mode;
    if (rtt->mode == "bridge") {
      j["host"] = rtt->host;
      j["port"] = rtt->port;
    } else {
      j["device"] = rtt->device;
      j["interface"] = rtt->targetInterface;
      j["speedKHz"] = rtt->speedKHz;
      if (!rtt->serialNumber.empty()) j["serialNumber"] = rtt->serialNumber;
    }
    if (!rtt->rttAddress.empty()) j["rttAddress"] = rtt->rttAddress;
    j["connectTimeoutMs"] = rtt->connectTimeoutMs;
  } else if (const auto* can = std::get_if<CanFdSettings>(&s)) {
    auto timingJson = [](const CanBitTimingConfig& t) {
      Json tj = Json::object();
      tj["brp"] = t.brp;
      tj["tseg1"] = t.tseg1;
      tj["tseg2"] = t.tseg2;
      tj["sjw"] = t.sjw;
      return tj;
    };
    j["driverMode"] = can->driverMode;
    if (!can->portName.empty()) j["portName"] = can->portName;
    j["deviceType"] = can->deviceType;
    j["deviceIndex"] = can->deviceIndex;
    j["channelCount"] = can->channelCount;
    j["saveToFlash"] = can->saveToFlash;
    Json chs = Json::array();
    for (const CanSubChannelConfig& sub : can->channels) {
      Json sc = Json::object();
      sc["enabled"] = sub.enabled;
      sc["protocol"] = sub.protocol;
      sc["canfdStandard"] = sub.canfdStandard;
      sc["workMode"] = sub.workMode;
      sc["arbBaud"] = sub.arbBaud;
      sc["dataBaud"] = sub.dataBaud;
      sc["customBaud"] = sub.customBaud;
      sc["arbTiming"] = timingJson(sub.arbTiming);
      sc["dataTiming"] = timingJson(sub.dataTiming);
      if (!sub.customBaudString.empty()) sc["customBaudString"] = sub.customBaudString;
      sc["resistanceEnabled"] = sub.resistanceEnabled;
      sc["filterEnabled"] = sub.filterEnabled;
      Json flts = Json::array();
      for (const CanFilterRule& r : sub.filters) {
        Json fj = Json::object();
        fj["enabled"] = r.enabled;
        fj["extended"] = r.extended;
        fj["acceptId"] = r.acceptId;
        fj["mask"] = r.mask;
        flts.push_back(std::move(fj));
      }
      sc["filters"] = std::move(flts);
      chs.push_back(std::move(sc));
    }
    j["channels"] = std::move(chs);
    if (!can->groupSend.empty()) {
      Json gs = Json::object();
      gs["periodMs"] = can->groupSend.periodMs;
      gs["repeatCount"] = can->groupSend.repeatCount;
      gs["txMode"] = can->groupSend.txMode;
      Json items = Json::array();
      for (const CanGroupSendItem& it : can->groupSend.items) {
        Json ij = Json::object();
        ij["enabled"] = it.enabled;
        ij["channelIndex"] = it.channelIndex;
        ij["id"] = it.id;
        ij["extended"] = it.extended;
        ij["remote"] = it.remote;
        ij["canfd"] = it.canfd;
        ij["brs"] = it.brs;
        ij["dlc"] = it.dlc;
        ij["dataHex"] = it.dataHex;
        ij["delayMs"] = it.delayMs;
        items.push_back(std::move(ij));
      }
      gs["items"] = std::move(items);
      j["groupSend"] = std::move(gs);
    }
  }
  return j;
}

Json toJson(const Channel& c) {
  Json j = Json::object();
  j["id"] = c.id;
  j["displayName"] = c.displayName;
  j["type"] = toString(c.type());
  j["settings"] = toJson(c.settings);
  return j;
}

Json toJson(const Project& p) {
  Json j = Json::object();
  j["schemaVersion"] = kSchemaVersion;
  j["projectId"] = p.projectId;
  j["projectName"] = p.projectName;
  Json channels = Json::array();
  for (const Channel& c : p.channels) channels.push_back(toJson(c));
  j["channels"] = std::move(channels);
  Json presets = Json::array();
  for (const Preset& x : p.presets) {
    Json e = Json::object();
    e["id"] = x.id;
    e["name"] = x.name;
    e["encoding"] = toString(x.encoding);
    e["data"] = x.data;
    if (!x.channelId.empty()) e["channelId"] = x.channelId;
    presets.push_back(std::move(e));
  }
  j["presets"] = std::move(presets);
  Json filters = Json::array();
  for (const Filter& x : p.filters) {
    Json e = Json::object();
    e["id"] = x.id;
    e["name"] = x.name;
    e["direction"] = toString(x.direction);
    if (!x.channelId.empty()) e["channelId"] = x.channelId;
    filters.push_back(std::move(e));
  }
  j["filters"] = std::move(filters);
  Json parsers = Json::array();
  for (const Parser& x : p.parsers) {
    Json e = Json::object();
    e["id"] = x.id;
    e["channelId"] = x.channelId;
    e["protocol"] = toString(x.protocol);
    parsers.push_back(std::move(e));
  }
  j["parsers"] = std::move(parsers);
  if (!p.multiSend.empty()) j["multiSend"] = multiSendJson(p.multiSend);
  Json ui = Json::object();
  if (!p.uiState.selectedChannelId.empty()) ui["selectedChannelId"] = p.uiState.selectedChannelId;
  j["uiState"] = std::move(ui);
  return j;
}

// ---------------------------------------------------------------- API helpers ----

std::optional<ValidationError> parseChannelDefinition(const Json& body, Channel& out) {
  try {
    if (!body.is_object()) fail("", "请求体应为 JSON 对象");
    Channel c;
    parseChannelFields(Obj{body, ""}, false, c);
    out.displayName = std::move(c.displayName);
    out.settings = std::move(c.settings);
    return std::nullopt;
  } catch (const Failure& f) {
    return f.error;
  }
}

std::optional<ValidationError> applySettingsUpdate(const Json& body, Project& p) {
  try {
    if (!body.is_object()) fail("", "请求体应为 JSON 对象");
    const Obj o{body, ""};
    o.allow({"projectName", "presets", "filters", "parsers", "multiSend", "uiState", "expectedRevision"});
    Project next = p;
    bool any = false;
    if (auto it = body.find("projectName"); it != body.end()) {
      next.projectName = readName(*it, "projectName");
      any = true;
    }
    if (auto it = body.find("presets"); it != body.end()) {
      next.presets = parseList(*it, "presets", parsePreset);
      any = true;
    }
    if (auto it = body.find("filters"); it != body.end()) {
      next.filters = parseList(*it, "filters", parseFilter);
      any = true;
    }
    if (auto it = body.find("parsers"); it != body.end()) {
      next.parsers = parseList(*it, "parsers", parseParser);
      any = true;
    }
    if (auto it = body.find("multiSend"); it != body.end()) {
      next.multiSend = it->is_null() ? MultiSendConfig{} : parseMultiSend(*it, "multiSend");
      any = true;
    }
    if (auto it = body.find("uiState"); it != body.end()) {
      next.uiState = parseUiState(*it, "uiState");
      any = true;
    }
    if (!any) fail("", "至少需要 projectName、presets、filters、parsers、multiSend、uiState 中的一项");
    crossCheck(next);
    p = std::move(next);
    return std::nullopt;
  } catch (const Failure& f) {
    return f.error;
  }
}

std::optional<ValidationError> validate(const Project& p) {
  try {
    crossCheck(p);
    // Check even empty native models before toJson omits the optional field.
    (void)parseMultiSend(multiSendJson(p.multiSend), "multiSend");
    return std::nullopt;
  } catch (const Failure& f) {
    return f.error;
  }
}

void removeChannel(Project& p, std::string_view channelId) {
  const std::string id(channelId);  // the view may point into the channel being erased
  auto it = std::find_if(p.channels.begin(), p.channels.end(), [&](const Channel& c) { return c.id == id; });
  if (it == p.channels.end()) return;
  p.channels.erase(it);
  for (Preset& x : p.presets) {
    if (x.channelId == id) x.channelId.clear();
  }
  for (Filter& x : p.filters) {
    if (x.channelId == id) x.channelId.clear();
  }
  p.parsers.erase(std::remove_if(p.parsers.begin(), p.parsers.end(), [&](const Parser& x) { return x.channelId == id; }),
                  p.parsers.end());
  if (p.uiState.selectedChannelId == id) p.uiState.selectedChannelId.clear();
}

}  // namespace edt::project
