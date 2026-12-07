#pragma once
// Project model, validation and JSON mapping (docs/ARCHITECTURE.md "工程文件",
// docs/API.md "工程与通道配置"). Pure logic: no Win32 and no I/O; file access is in
// project/project_file.h.
//
// Validation rules (all errors carry a JSON path such as "channels[0].settings.stopBits"
// and a Chinese message):
//  * Unknown members are rejected everywhere ("未知字段"). Types must match exactly
//    (no "115200" for a number, no 1.0 for an integer field).
//  * IDs (projectId and every entity id): non-empty strings, at most 128 code points,
//    no control characters (U+0000-U+001F, U+007F) and no '/'. Unique within each list.
//  * Names (projectName, displayName, preset/filter name): strings of at most 200 code
//    points; may be empty. A missing projectName becomes "" (the only silent fix).
//  * schemaVersion must be the integer 1.
//  * Serial: portName "COM<n>" with n = 1..9999 (upper-case COM, no leading zero);
//    baudRate integer 1..2147483647; dataBits 5..8; parity none|odd|even|mark|space;
//    stopBits the JSON number 1, 1.5 or 2; flowControl none|hardware|software;
//    5 data bits with 2 stop bits and 6..8 data bits with 1.5 stop bits are rejected.
//  * tcpClient: host = hostname or IP literal (non-empty, at most 253 chars);
//    port 1..65535; connectTimeoutMs integer 1..60000.
//  * tcpServer: localAddress = IPv4 or IPv6 literal; localPort 0..65535 (0 = system-assigned).
//  * udp: localAddress IP literal; localPort 0..65535; remoteAddress (hostname or IP) and
//    remotePort (1..65535) are both present or both absent. Absent, null and "" count as
//    absent for remoteAddress; remotePort absent or null counts as absent. Serialized by
//    omitting both members when absent.
//  * jlinkRtt: mode "bridge" uses the tcpClient host/port/timeout rules. Mode "usb"
//    requires a SEGGER device name (1..128 ASCII [A-Za-z0-9_.+-], alphanumeric first),
//    interface SWD|JTAG, speedKHz 1..100000 and connectTimeoutMs 1..60000. Optional
//    serialNumber is a string of 1..10 decimal digits in the range 1..4294967295.
//  * presets: encoding hex|base64|text, data string that decodes under that encoding
//    (core/bytes.h rules for hex/base64; text is sent as UTF-8), decoded size <= 1 MiB;
//    optional channelId.
//  * filters: direction rx|tx|both; optional channelId.
//  * parsers: protocol modbusRtu (serial channels with dataBits 8 only) or modbusTcp
//    (tcpClient or tcpServer channels only); at most one parser per channel.
//  * Every channelId reference (presets, filters, parsers, uiState.selectedChannelId)
//    must name an existing channel. An optional channelId may be absent or null.
//  * uiState: object with optional selectedChannelId; an empty object is valid.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "core/json.h"

namespace edt::project {

constexpr int kSchemaVersion = 1;
constexpr size_t kMaxPresetBytes = 1024 * 1024;

enum class ChannelType { Serial, TcpClient, TcpServer, Udp, JLinkRtt, CanFd };
const char* toString(ChannelType t);  // "serial", "tcpClient", "tcpServer", "udp", "jlinkRtt", "canFd"
std::optional<ChannelType> channelTypeFromString(std::string_view s);

enum class Parity { None, Odd, Even, Mark, Space };
enum class StopBits { One, OnePointFive, Two };
enum class FlowControl { None, Hardware, Software };
const char* toString(Parity p);        // "none", "odd", "even", "mark", "space"
const char* toString(FlowControl f);   // "none", "hardware", "software"
double stopBitsValue(StopBits s);      // 1.0, 1.5, 2.0

struct SerialSettings {
  std::string portName;  // "COM3"
  uint32_t baudRate = 115200;
  int dataBits = 8;
  Parity parity = Parity::None;
  StopBits stopBits = StopBits::One;
  FlowControl flowControl = FlowControl::None;
};
// Start bit + data bits + parity bit (if any) + stop bits, e.g. 10 for 8N1, 11 for 8E1.
double bitsPerCharacter(const SerialSettings& s);

struct TcpClientSettings {
  std::string host;
  uint16_t port = 0;
  uint32_t connectTimeoutMs = 3000;
};

struct TcpServerSettings {
  std::string localAddress;  // IP literal, e.g. "127.0.0.1", "0.0.0.0", "::"
  uint16_t localPort = 0;    // 0 = system-assigned; the actual port is in the channel endpoint
};

struct UdpSettings {
  std::string localAddress;
  uint16_t localPort = 0;
  std::string remoteAddress;  // empty = receive only, sending is refused
  uint16_t remotePort = 0;    // 0 when remoteAddress is empty
  bool hasRemote() const { return !remoteAddress.empty(); }
};

struct JLinkRttSettings {
  std::string mode = "usb";
  std::string device;                      // USB: SEGGER device name
  std::string targetInterface = "SWD";      // USB: SWD or JTAG (JSON member "interface")
  uint32_t speedKHz = 4000;                // USB: debug interface clock
  std::string serialNumber;                // USB: empty = select automatically
  std::string host;                        // bridge: existing RTT server
  uint16_t port = 19021;                   // SEGGER RTT Telnet default
  std::string rttAddress;                  // optional: "0x20000400" or "0x20000000 0x20000"
  uint32_t connectTimeoutMs = 10000;        // both modes
};

struct CanFilterRule {
  bool enabled = true;
  bool extended = false;
  uint32_t acceptId = 0;
  uint32_t mask = 0x7FF;
};

struct CanBitTimingConfig {
  uint16_t brp = 6;
  uint8_t tseg1 = 15;
  uint8_t tseg2 = 4;
  uint8_t sjw = 1;
};

struct CanSubChannelConfig {
  bool enabled = false;
  std::string protocol = "canfd";       // "can" | "canfd"
  std::string canfdStandard = "iso";    // "iso" | "nonIso"
  std::string workMode = "normal";      // "normal" | "listenOnly"
  uint32_t arbBaud = 500000;
  uint32_t dataBaud = 2000000;
  bool customBaud = false;
  CanBitTimingConfig arbTiming{};
  CanBitTimingConfig dataTiming{};
  std::string customBaudString;
  bool resistanceEnabled = false;
  bool filterEnabled = false;
  std::vector<CanFilterRule> filters;
};

struct CanGroupSendItem {
  bool enabled = true;
  uint8_t channelIndex = 0;
  uint32_t id = 0x100;
  bool extended = false;
  bool remote = false;
  bool canfd = false;
  bool brs = false;
  uint8_t dlc = 8;
  std::string dataHex;
  uint32_t delayMs = 100;
};

struct CanGroupSendConfig {
  uint32_t periodMs = 1000;
  int32_t repeatCount = 1;  // -1 = continuous, else 1..10000000
  uint8_t txMode = 0;       // 0..3
  std::vector<CanGroupSendItem> items;
  bool empty() const {
    return items.empty() && periodMs == 1000 && repeatCount == 1 && txMode == 0;
  }
};

struct CanFdSettings {
  std::string driverMode = "native";  // "native" | "zlgcan"
  std::string portName;               // COMx (required in native mode)
  uint32_t deviceType = 42;           // ZLG device type: 3, 4, 41, 42, 43, 200, 201
  uint32_t deviceIndex = 0;           // 0..15
  uint8_t channelCount = 1;           // 1, 2, or 4
  bool saveToFlash = false;
  std::vector<CanSubChannelConfig> channels{1};
  CanGroupSendConfig groupSend;
};

// The variant index matches ChannelType order.
using ChannelSettings = std::variant<SerialSettings, TcpClientSettings, TcpServerSettings,
                                     UdpSettings, JLinkRttSettings, CanFdSettings>;
ChannelType typeOf(const ChannelSettings& s);

struct Channel {
  std::string id;
  std::string displayName;
  ChannelSettings settings;
  ChannelType type() const { return typeOf(settings); }
};

enum class PresetEncoding { Hex, Base64, Text };
const char* toString(PresetEncoding e);  // "hex", "base64", "text"

struct Preset {
  std::string id;
  std::string name;
  PresetEncoding encoding = PresetEncoding::Hex;
  std::string data;
  std::string channelId;  // empty = not bound to a channel
};

enum class FilterDirection { Rx, Tx, Both };
const char* toString(FilterDirection d);  // "rx", "tx", "both"

struct Filter {
  std::string id;
  std::string name;
  FilterDirection direction = FilterDirection::Both;
  std::string channelId;  // empty = all channels
};

enum class ParserProtocol { ModbusRtu, ModbusTcp };
const char* toString(ParserProtocol p);  // "modbusRtu", "modbusTcp"

struct Parser {
  std::string id;
  std::string channelId;
  ParserProtocol protocol = ParserProtocol::ModbusRtu;
};

struct UiState {
  std::string selectedChannelId;  // empty = nothing selected
};

struct MultiSendItem {
  bool enabled = false;
  std::string name;  // <= 100 code points, optional button/row label
  std::string data;  // <= 65536 UTF-8 bytes, raw payload text or hex
};

struct MultiSendConfig {
  bool hexMode = true;
  bool appendNewline = false;
  bool appendChecksum = false;
  bool numpadShortcut = false;
  uint32_t periodMs = 1000;   // 10..3600000
  uint32_t activePage = 0;    // 0-based page index
  std::vector<std::vector<MultiSendItem>> pages;  // 0..20 pages; each non-empty page has 1..10 items
  bool empty() const { return pages.empty(); }
};

struct Project {
  std::string projectId;
  std::string projectName;
  std::vector<Channel> channels;
  std::vector<Preset> presets;
  std::vector<Filter> filters;
  std::vector<Parser> parsers;
  MultiSendConfig multiSend;
  UiState uiState;

  const Channel* findChannel(std::string_view id) const;
  Channel* findChannel(std::string_view id);
  const Parser* parserFor(std::string_view channelId) const;
};

struct ValidationError {
  std::string path;     // "" for the document itself, else e.g. "channels[0].settings.stopBits"
  std::string message;  // Chinese, without the path
  std::string text() const { return path.empty() ? message : path + "：" + message; }
};

// Whole document (project file contents). On success `out` holds the model; on error
// `out` is unspecified. Includes all reference checks of validate().
std::optional<ValidationError> parseProject(const Json& doc, Project& out);
// Members in this order: schemaVersion, projectId, projectName, channels, presets,
// filters, parsers, optional multiSend, uiState. Optional members that are empty are omitted
// (channelId of presets/filters, uiState.selectedChannelId, udp remote pair).
Json toJson(const Project& p);

// Channel definition from the API: exactly the members displayName, type and settings
// (all required); expectedRevision, which API bodies carry, is skipped here (the engine
// checks it). Error paths are relative: "displayName", "settings.baudRate", ...
// Does not set out.id. On error `out` is unchanged.
std::optional<ValidationError> parseChannelDefinition(const Json& body, Channel& out);
Json toJson(const Channel& c);            // {id, displayName, type, settings}
Json toJson(const ChannelSettings& s);    // settings object only

// PUT /projects/settings: `body` may contain any non-empty subset of projectName,
// presets, filters, parsers and uiState, plus expectedRevision, which is skipped (the
// engine checks it); anything else is rejected. Provided lists
// replace the old lists entirely. On success `p` is updated; on error `p` is unchanged.
// Error paths are relative to the body, e.g. "presets[2].data".
std::optional<ValidationError> applySettingsUpdate(const Json& body, Project& p);

// Cross-entity checks on a model built in code (after create/replace of a channel):
// unique IDs per list, valid references, parser/channel compatibility, one parser per
// channel, and complete multiSend validation (including canonical empty configuration).
// Paths use the project document layout ("parsers[0].channelId").
std::optional<ValidationError> validate(const Project& p);

// Remove a channel and every reference to it: presets and filters bound to it become
// unbound (channelId cleared), parsers bound to it are removed, and uiState selection
// pointing at it is cleared. No-op if the id does not exist.
void removeChannel(Project& p, std::string_view channelId);

// True if `s` is an IPv4 dotted-quad or an RFC 4291 IPv6 literal (no zone, no brackets).
bool isIpLiteral(std::string_view s);
// True for IP literals and hostnames: dot-separated labels of [A-Za-z0-9_-], 1..63 chars,
// not starting or ending with '-', total length <= 253, no trailing dot.
bool isHostName(std::string_view s);

}  // namespace edt::project
