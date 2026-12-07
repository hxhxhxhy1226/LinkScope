// Tests for project/project.h (model, validation, JSON mapping) and
// project/project_file.h (load and atomic save). File tests use a fresh directory under
// GetTempPathW that is removed afterwards.

#include <windows.h>

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "core/json.h"
#include "core/strings.h"
#include "project/project.h"
#include "project/project_file.h"
#include "testing.h"

using namespace edt;
using namespace edt::project;

namespace {

// docs/ARCHITECTURE.md "工程文件": the minimal valid v1 project.
const char* const kMinimalDoc = R"({
  "schemaVersion": 1,
  "projectId": "bench-01",
  "projectName": "台架调试",
  "channels": [],
  "presets": [],
  "filters": [],
  "parsers": [],
  "uiState": {}
})";

// Every channel type and every optional member, written in the order toJson() uses, so
// toJson(parse(kFullDoc)) dumps exactly like Json::parse(kFullDoc).
const char* const kFullDoc = R"({
  "schemaVersion": 1,
  "projectId": "prj-7f3a",
  "projectName": "产线调试",
  "channels": [
    {"id": "ch-serial", "displayName": "主控板 RS-485", "type": "serial", "settings": {"portName": "COM3",
     "baudRate": 115200, "dataBits": 8, "parity": "even", "stopBits": 1, "flowControl": "none"}},
    {"id": "ch-client", "displayName": "PLC", "type": "tcpClient",
     "settings": {"host": "192.168.1.10", "port": 502, "connectTimeoutMs": 3000}},
    {"id": "ch-server", "displayName": "", "type": "tcpServer", "settings": {"localAddress": "0.0.0.0", "localPort": 0}},
    {"id": "ch-udp", "displayName": "广播口", "type": "udp", "settings": {"localAddress": "::", "localPort": 9000,
     "remoteAddress": "plc-2.local", "remotePort": 9001}},
    {"id": "ch-udp-rx", "displayName": "只收", "type": "udp", "settings": {"localAddress": "127.0.0.1", "localPort": 9002}},
    {"id": "ch-old", "displayName": "旧设备", "type": "serial", "settings": {"portName": "COM12", "baudRate": 9600,
     "dataBits": 5, "parity": "none", "stopBits": 1.5, "flowControl": "hardware"}},
    {"id": "ch-rtt-probe", "displayName": "主板 RTT", "type": "jlinkRtt", "settings": {"mode": "usb",
     "device": "STM32F407VG", "interface": "SWD", "speedKHz": 4000, "serialNumber": "0123456789", "connectTimeoutMs": 10000}},
    {"id": "ch-rtt-bridge", "displayName": "IDE RTT", "type": "jlinkRtt", "settings": {"mode": "bridge",
     "host": "localhost", "port": 19021, "connectTimeoutMs": 3000}}
  ],
  "presets": [
    {"id": "pre-1", "name": "读状态", "encoding": "hex", "data": "00 FF 41 0D 0A", "channelId": "ch-serial"},
    {"id": "pre-2", "name": "", "encoding": "base64", "data": "AQMAAAAC"},
    {"id": "pre-3", "name": "AT", "encoding": "text", "data": "AT\r\n"}
  ],
  "filters": [
    {"id": "flt-1", "name": "收", "direction": "rx"},
    {"id": "flt-2", "name": "PLC 发", "direction": "tx", "channelId": "ch-client"}
  ],
  "parsers": [
    {"id": "par-1", "channelId": "ch-serial", "protocol": "modbusRtu"},
    {"id": "par-2", "channelId": "ch-client", "protocol": "modbusTcp"}
  ],
  "uiState": {"selectedChannelId": "ch-serial"}
})";

Json J(const char* text) { return Json::parse(text); }
Json full() { return J(kFullDoc); }

// `doc` with the value at a JSON pointer set (missing members and array slots are created).
Json with(Json doc, const std::string& pointer, Json value) {
  doc[Json::json_pointer(pointer)] = std::move(value);
  return doc;
}

// `doc` without the object member at a JSON pointer.
Json without(Json doc, const std::string& pointer) {
  const Json::json_pointer ptr(pointer);
  doc[ptr.parent_pointer()].erase(ptr.back());
  return doc;
}

std::string repeat(const std::string& s, size_t n) {
  std::string out;
  for (size_t i = 0; i < n; ++i) out += s;
  return out;
}

bool contains(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

std::optional<ValidationError> errorOf(const Json& doc) {
  Project p;
  return parseProject(doc, p);
}
// Path of the error parseProject() reports, or "<valid>".
std::string errorPath(const Json& doc) {
  const auto err = errorOf(doc);
  return err ? err->path : "<valid>";
}

std::string errorMessage(const Json& doc) {
  const auto err = errorOf(doc);
  return err ? err->message : "<valid>";
}

// "<s>: yes" or "<s>: no", so that a failing check names the input.
std::string verdict(bool (*fn)(std::string_view), const std::string& s) { return s + (fn(s) ? ": yes" : ": no"); }

// kFullDoc with channel 5 ("ch-old", no parser) changed to 8N1, for the serial checks.
Json serialDoc() { return with(with(full(), "/channels/5/settings/dataBits", 8), "/channels/5/settings/stopBits", 1); }

Json serialWith(const std::string& member, Json value) {
  return with(serialDoc(), "/channels/5/settings/" + member, std::move(value));
}

}  // namespace

#define EXPECT_PATH(doc, path) CHECK_EQ(errorPath(doc), std::string(path))
#define EXPECT_VALID(doc) CHECK_EQ(errorPath(doc), std::string("<valid>"))

EDT_TEST(enum_strings_and_serial_helpers) {
  CHECK_EQ(std::string(toString(ChannelType::Serial)), "serial");
  CHECK_EQ(std::string(toString(ChannelType::TcpClient)), "tcpClient");
  CHECK_EQ(std::string(toString(ChannelType::TcpServer)), "tcpServer");
  CHECK_EQ(std::string(toString(ChannelType::Udp)), "udp");
  CHECK_EQ(std::string(toString(ChannelType::JLinkRtt)), "jlinkRtt");
  for (ChannelType t : {ChannelType::Serial, ChannelType::TcpClient, ChannelType::TcpServer,
                        ChannelType::Udp, ChannelType::JLinkRtt})
    CHECK(channelTypeFromString(toString(t)) == t);
  CHECK(!channelTypeFromString("Serial"));
  CHECK(!channelTypeFromString("tcp"));
  CHECK(!channelTypeFromString(""));
  CHECK_EQ(std::string(toString(Parity::None)) + "," + toString(Parity::Odd) + "," + toString(Parity::Even) + "," +
               toString(Parity::Mark) + "," + toString(Parity::Space),
           "none,odd,even,mark,space");
  CHECK_EQ(std::string(toString(FlowControl::None)) + "," + toString(FlowControl::Hardware) + "," +
               toString(FlowControl::Software),
           "none,hardware,software");
  CHECK_EQ(std::string(toString(PresetEncoding::Hex)) + "," + toString(PresetEncoding::Base64) + "," +
               toString(PresetEncoding::Text),
           "hex,base64,text");
  CHECK_EQ(std::string(toString(FilterDirection::Rx)) + "," + toString(FilterDirection::Tx) + "," +
               toString(FilterDirection::Both),
           "rx,tx,both");
  CHECK_EQ(std::string(toString(ParserProtocol::ModbusRtu)) + "," + toString(ParserProtocol::ModbusTcp),
           "modbusRtu,modbusTcp");
  CHECK_EQ(stopBitsValue(StopBits::One), 1.0);
  CHECK_EQ(stopBitsValue(StopBits::OnePointFive), 1.5);
  CHECK_EQ(stopBitsValue(StopBits::Two), 2.0);
  SerialSettings s;  // defaults: 8N1
  CHECK_EQ(bitsPerCharacter(s), 10.0);
  s.parity = Parity::Even;
  CHECK_EQ(bitsPerCharacter(s), 11.0);
  s.dataBits = 7;
  s.parity = Parity::Odd;
  s.stopBits = StopBits::Two;
  CHECK_EQ(bitsPerCharacter(s), 11.0);
  s.dataBits = 5;
  s.parity = Parity::Space;  // mark and space still send a parity bit
  s.stopBits = StopBits::OnePointFive;
  CHECK_EQ(bitsPerCharacter(s), 8.5);
  const ChannelSettings udp = UdpSettings{};
  CHECK(typeOf(udp) == ChannelType::Udp);
  CHECK(typeOf(ChannelSettings()) == ChannelType::Serial);
  Channel c;
  c.settings = TcpServerSettings{};
  CHECK(c.type() == ChannelType::TcpServer);
  c.settings = TcpClientSettings{};
  CHECK(c.type() == ChannelType::TcpClient);
}

EDT_TEST(minimal_file_from_architecture_md) {
  Project p;
  p.projectName = "old";
  CHECK(!parseProject(J(kMinimalDoc), p));
  CHECK_EQ(p.projectId, "bench-01");
  CHECK_EQ(p.projectName, "台架调试");
  CHECK(p.channels.empty() && p.presets.empty() && p.filters.empty() && p.parsers.empty());
  CHECK(p.uiState.selectedChannelId.empty());
  CHECK_EQ(toJson(p).dump(), J(kMinimalDoc).dump());
  // Older v1 files without projectName load with "" (the only silent fix).
  Project q;
  CHECK(!parseProject(without(J(kMinimalDoc), "/projectName"), q));
  CHECK_EQ(q.projectName, "");
  CHECK_EQ(toJson(q).dump(), with(J(kMinimalDoc), "/projectName", "").dump());
}

EDT_TEST(full_project_round_trip) {
  Project p;
  if (auto err = parseProject(full(), p)) FAIL(err->text());
  CHECK_EQ(p.projectId, "prj-7f3a");
  CHECK_EQ(p.projectName, "产线调试");
  CHECK_EQ(p.channels.size(), size_t(8));
  CHECK_EQ(p.channels[0].displayName, "主控板 RS-485");
  const auto& serial = std::get<SerialSettings>(p.channels[0].settings);
  CHECK_EQ(serial.portName, "COM3");
  CHECK_EQ(serial.baudRate, 115200u);
  CHECK_EQ(serial.dataBits, 8);
  CHECK(serial.parity == Parity::Even);
  CHECK(serial.stopBits == StopBits::One);
  CHECK(serial.flowControl == FlowControl::None);
  const auto& client = std::get<TcpClientSettings>(p.channels[1].settings);
  CHECK_EQ(client.host, "192.168.1.10");
  CHECK_EQ(client.port, 502);
  CHECK_EQ(client.connectTimeoutMs, 3000u);
  const auto& server = std::get<TcpServerSettings>(p.channels[2].settings);
  CHECK_EQ(server.localAddress, "0.0.0.0");
  CHECK_EQ(server.localPort, 0);
  CHECK_EQ(p.channels[2].displayName, "");
  const auto& udp = std::get<UdpSettings>(p.channels[3].settings);
  CHECK(udp.hasRemote());
  CHECK_EQ(udp.localAddress, "::");
  CHECK_EQ(udp.remoteAddress, "plc-2.local");
  CHECK_EQ(udp.remotePort, 9001);
  const auto& rxOnly = std::get<UdpSettings>(p.channels[4].settings);
  CHECK(!rxOnly.hasRemote());
  CHECK_EQ(rxOnly.remotePort, 0);
  const auto& old = std::get<SerialSettings>(p.channels[5].settings);
  CHECK_EQ(old.dataBits, 5);
  CHECK(old.stopBits == StopBits::OnePointFive);
  CHECK(old.flowControl == FlowControl::Hardware);
  CHECK(p.presets[0].encoding == PresetEncoding::Hex);
  CHECK_EQ(p.presets[0].data, "00 FF 41 0D 0A");
  CHECK_EQ(p.presets[0].channelId, "ch-serial");
  CHECK(p.presets[1].encoding == PresetEncoding::Base64);
  CHECK_EQ(p.presets[1].channelId, "");
  CHECK_EQ(p.presets[2].data, "AT\r\n");
  CHECK(p.filters[0].direction == FilterDirection::Rx);
  CHECK_EQ(p.filters[0].channelId, "");
  CHECK_EQ(p.filters[1].channelId, "ch-client");
  CHECK(p.parsers[0].protocol == ParserProtocol::ModbusRtu);
  CHECK(p.parsers[1].protocol == ParserProtocol::ModbusTcp);
  CHECK_EQ(p.uiState.selectedChannelId, "ch-serial");
  CHECK(p.findChannel("ch-udp") == &p.channels[3]);
  CHECK(p.findChannel("nope") == nullptr);
  CHECK(p.parserFor("ch-client") == &p.parsers[1]);
  CHECK(p.parserFor("ch-udp") == nullptr);
  const Project& cp = p;
  CHECK(cp.findChannel("ch-old") == &cp.channels[5]);

  // Same members in the same order; 1 stays an integer and 1.5 a float.
  const Json out = toJson(p);
  CHECK_EQ(out.dump(), full().dump());
  std::string keys;
  for (auto it = out.begin(); it != out.end(); ++it) keys += it.key() + ",";
  CHECK_EQ(keys, "schemaVersion,projectId,projectName,channels,presets,filters,parsers,uiState,");
  CHECK_EQ(out.at("channels").at(5).at("settings").dump(),
           R"({"portName":"COM12","baudRate":9600,"dataBits":5,"parity":"none","stopBits":1.5,"flowControl":"hardware"})");
  CHECK(out.at("channels").at(0).at("settings").at("stopBits").is_number_integer());
  CHECK_EQ(out.at("channels").at(3).at("settings").dump(),
           R"({"localAddress":"::","localPort":9000,"remoteAddress":"plc-2.local","remotePort":9001})");
  CHECK_EQ(toJson(p.channels[4]).dump(),
           R"({"id":"ch-udp-rx","displayName":"只收","type":"udp","settings":{"localAddress":"127.0.0.1","localPort":9002}})");
  CHECK_EQ(toJson(p.channels[1].settings).dump(), R"({"host":"192.168.1.10","port":502,"connectTimeoutMs":3000})");
  CHECK_EQ(toJson(p.channels[2].settings).dump(), R"({"localAddress":"0.0.0.0","localPort":0})");
  SerialSettings two;
  two.portName = "COM1";
  two.stopBits = StopBits::Two;
  CHECK_EQ(toJson(ChannelSettings(two)).dump(),
           R"({"portName":"COM1","baudRate":115200,"dataBits":8,"parity":"none","stopBits":2,"flowControl":"none"})");

  // The indented text form parses back to the same model.
  Project again;
  CHECK(!parseProject(Json::parse(out.dump(2)), again));
  CHECK_EQ(toJson(again).dump(), out.dump());
}

EDT_TEST(unknown_members_rejected) {
  EXPECT_PATH(with(full(), "/extra", 1), "extra");
  CHECK_EQ(errorMessage(with(full(), "/extra", 1)), "未知字段");
  EXPECT_PATH(with(full(), "/channels/1/Type", "tcpClient"), "channels[1].Type");
  EXPECT_PATH(with(full(), "/channels/0/state", "running"), "channels[0].state");  // runtime state is not saved
  EXPECT_PATH(with(full(), "/channels/0/settings/readTimeoutMs", 1), "channels[0].settings.readTimeoutMs");
  EXPECT_PATH(with(full(), "/channels/1/settings/localPort", 1), "channels[1].settings.localPort");
  EXPECT_PATH(with(full(), "/channels/2/settings/remotePort", 1), "channels[2].settings.remotePort");
  EXPECT_PATH(with(full(), "/channels/3/settings/broadcast", true), "channels[3].settings.broadcast");
  EXPECT_PATH(with(full(), "/presets/1/repeat", 2), "presets[1].repeat");
  EXPECT_PATH(with(full(), "/filters/1/pattern", "x"), "filters[1].pattern");
  EXPECT_PATH(with(full(), "/parsers/0/unitId", 1), "parsers[0].unitId");
  EXPECT_PATH(with(full(), "/uiState/scrollTop", 0), "uiState.scrollTop");
}

EDT_TEST(types_must_match_exactly) {
  EXPECT_PATH(with(full(), "/channels/0/settings/baudRate", "115200"), "channels[0].settings.baudRate");
  CHECK_EQ(errorMessage(with(full(), "/channels/0/settings/baudRate", "115200")), "应为整数");
  // 1.0 is a JSON number but not an integer.
  EXPECT_PATH(with(full(), "/channels/0/settings/baudRate", J("115200.0")), "channels[0].settings.baudRate");
  EXPECT_PATH(with(full(), "/channels/0/settings/dataBits", J("8.0")), "channels[0].settings.dataBits");
  EXPECT_PATH(with(full(), "/channels/1/settings/connectTimeoutMs", J("3e3")), "channels[1].settings.connectTimeoutMs");
  EXPECT_PATH(with(full(), "/channels/1/settings/port", true), "channels[1].settings.port");
  EXPECT_PATH(with(full(), "/channels/2/settings/localPort", J("null")), "channels[2].settings.localPort");
  EXPECT_PATH(with(full(), "/channels/3/settings/remotePort", "9001"), "channels[3].settings.remotePort");
  EXPECT_PATH(with(full(), "/channels/3/settings/remotePort", J("9001.0")), "channels[3].settings.remotePort");
  EXPECT_PATH(with(full(), "/channels/0/settings/parity", 0), "channels[0].settings.parity");
  EXPECT_PATH(with(full(), "/channels/0/settings/portName", 3), "channels[0].settings.portName");
  EXPECT_PATH(with(full(), "/channels/0/displayName", J("null")), "channels[0].displayName");
  EXPECT_PATH(with(full(), "/channels/0/type", 0), "channels[0].type");
  EXPECT_PATH(with(full(), "/channels/0/settings", J("[]")), "channels[0].settings");
  EXPECT_PATH(with(full(), "/channels/2", "ch-server"), "channels[2]");
  EXPECT_PATH(with(full(), "/channels", J("{}")), "channels");
  EXPECT_PATH(with(full(), "/presets", J("null")), "presets");
  EXPECT_PATH(with(full(), "/presets/0/data", J("[0]")), "presets[0].data");
  EXPECT_PATH(with(full(), "/presets/0/encoding", J("null")), "presets[0].encoding");
  EXPECT_PATH(with(full(), "/projectId", 7), "projectId");
  EXPECT_PATH(with(full(), "/uiState", J("[]")), "uiState");
  EXPECT_PATH(with(full(), "/uiState/selectedChannelId", 0), "uiState.selectedChannelId");
  // Text that is not UTF-8 can only come from code; the JSON parser already rejects it.
  EXPECT_PATH(with(full(), "/projectName", std::string("\xE4\xB8")), "projectName");
  CHECK_EQ(errorMessage(with(full(), "/projectName", std::string("\xE4\xB8"))), "不是有效的 UTF-8 文本");
  EXPECT_PATH(with(full(), "/presets/2/data", std::string("\xFF")), "presets[2].data");
  // The document itself must be an object.
  EXPECT_PATH(J("[]"), "");
  EXPECT_PATH(J("null"), "");
  CHECK_EQ(errorMessage(J("1")), "工程文件应为 JSON 对象");
}

EDT_TEST(schema_version_must_be_integer_1) {
  EXPECT_PATH(with(full(), "/schemaVersion", 2), "schemaVersion");
  CHECK_EQ(errorMessage(with(full(), "/schemaVersion", 2)), "不支持的工程版本 2，本程序只支持版本 1");
  // A newer file reports its version first, not the members this version does not know.
  EXPECT_PATH(with(with(full(), "/schemaVersion", 2), "/newFeature", J("{}")), "schemaVersion");
  EXPECT_PATH(with(full(), "/schemaVersion", 0), "schemaVersion");
  EXPECT_PATH(with(full(), "/schemaVersion", -1), "schemaVersion");
  EXPECT_PATH(with(full(), "/schemaVersion", "1"), "schemaVersion");
  EXPECT_PATH(with(full(), "/schemaVersion", J("1.0")), "schemaVersion");
  EXPECT_PATH(without(full(), "/schemaVersion"), "schemaVersion");
  CHECK_EQ(errorMessage(without(full(), "/schemaVersion")), "缺少必填字段");
}

EDT_TEST(id_rules) {
  EXPECT_PATH(with(full(), "/projectId", ""), "projectId");
  CHECK_EQ(errorMessage(with(full(), "/projectId", "")), "不能为空");
  EXPECT_PATH(without(full(), "/projectId"), "projectId");
  EXPECT_PATH(with(full(), "/projectId", "a/b"), "projectId");
  CHECK_EQ(errorMessage(with(full(), "/projectId", "a/b")), "不能包含字符 /");
  EXPECT_PATH(with(full(), "/channels/2/id", "ch/2"), "channels[2].id");
  EXPECT_PATH(with(full(), "/channels/2/id", "ch\n2"), "channels[2].id");
  CHECK_EQ(errorMessage(with(full(), "/channels/2/id", "ch\n2")), "不能包含控制字符");
  EXPECT_PATH(with(full(), "/presets/0/id", std::string("p\0", 2)), "presets[0].id");
  EXPECT_PATH(with(full(), "/filters/0/id", "f\x1F"), "filters[0].id");
  EXPECT_PATH(with(full(), "/parsers/0/id", "p\x7F"), "parsers[0].id");
  EXPECT_PATH(with(full(), "/parsers/0/id", 1), "parsers[0].id");
  EXPECT_PATH(without(full(), "/filters/1/id"), "filters[1].id");
  // At most 128 code points, whatever the byte count.
  EXPECT_VALID(with(full(), "/projectId", repeat("a", 128)));
  EXPECT_PATH(with(full(), "/projectId", repeat("a", 129)), "projectId");
  CHECK_EQ(errorMessage(with(full(), "/projectId", repeat("a", 129))), "不能超过 128 个字符");
  EXPECT_VALID(with(full(), "/channels/2/id", repeat("通", 128)));
  EXPECT_PATH(with(full(), "/channels/2/id", repeat("通", 129)), "channels[2].id");
  EXPECT_VALID(with(full(), "/channels/2/id", repeat("\xF0\x9F\x98\x80", 128)));
  EXPECT_PATH(with(full(), "/channels/2/id", repeat("\xF0\x9F\x98\x80", 129)), "channels[2].id");
  // Unique within each list (case-sensitive); the second occurrence is reported.
  EXPECT_PATH(with(full(), "/channels/4/id", "ch-udp"), "channels[4].id");
  CHECK_EQ(errorMessage(with(full(), "/channels/4/id", "ch-udp")), "ID “ch-udp” 重复");
  EXPECT_PATH(with(full(), "/presets/2/id", "pre-1"), "presets[2].id");
  EXPECT_PATH(with(full(), "/filters/1/id", "flt-1"), "filters[1].id");
  EXPECT_PATH(with(full(), "/parsers/1/id", "par-1"), "parsers[1].id");
  EXPECT_VALID(with(full(), "/channels/4/id", "CH-UDP"));
  EXPECT_VALID(with(full(), "/presets/0/id", "ch-serial"));  // lists do not share IDs
}

EDT_TEST(name_rules) {
  EXPECT_VALID(with(full(), "/projectName", repeat("名", 200)));
  EXPECT_PATH(with(full(), "/projectName", repeat("名", 201)), "projectName");
  CHECK_EQ(errorMessage(with(full(), "/projectName", repeat("a", 201))), "不能超过 200 个字符");
  EXPECT_VALID(with(full(), "/channels/1/displayName", repeat("a", 200)));
  EXPECT_PATH(with(full(), "/channels/1/displayName", repeat("a", 201)), "channels[1].displayName");
  EXPECT_PATH(with(full(), "/presets/2/name", repeat("预", 201)), "presets[2].name");
  EXPECT_PATH(with(full(), "/filters/0/name", repeat("滤", 201)), "filters[0].name");
  EXPECT_VALID(with(with(full(), "/projectName", ""), "/filters/0/name", ""));
  EXPECT_VALID(with(full(), "/channels/0/displayName", "A/B\t口"));  // the ID rules do not apply
  // Only projectName may be missing; null is a type error even there.
  EXPECT_VALID(without(full(), "/projectName"));
  EXPECT_PATH(with(full(), "/projectName", J("null")), "projectName");
  CHECK_EQ(errorMessage(with(full(), "/projectName", J("null"))), "应为字符串");
  EXPECT_PATH(without(full(), "/channels/0/displayName"), "channels[0].displayName");
  EXPECT_PATH(without(full(), "/presets/0/name"), "presets[0].name");
  EXPECT_PATH(without(full(), "/filters/0/name"), "filters[0].name");
}

namespace {

// Checks the error path for `doc` with `value` set at `pointer` ("<valid>" for none). The
// case is part of both sides, so a failing table entry names itself.
void expectCase(const Json& doc, const std::string& pointer, const Json& value, const std::string& path) {
  const std::string name = pointer + " = " + value.dump();
  CHECK_EQ(name + " -> " + errorPath(with(doc, pointer, value)), name + " -> " + path);
}

}  // namespace

EDT_TEST(serial_settings_ranges) {
  const Json base = serialDoc();  // channel 5 is 8N1 here
  const std::string s = "/channels/5/settings/";
  const std::string at = "channels[5].settings.";
  EXPECT_VALID(base);
  for (const char* v : {"COM1", "COM9", "COM10", "COM256", "COM9999"}) expectCase(base, s + "portName", v, "<valid>");
  for (const char* v : {"COM0", "COM01", "com3", "Com3", "COM", "COM10000", "COM3 ", " COM3", "COM-1", "COM1a",
                        "\\\\.\\COM3", "LPT1", ""})
    expectCase(base, s + "portName", v, at + "portName");
  CHECK_EQ(errorMessage(serialWith("portName", "COM01")), "应为 COM1 到 COM9999（大写 COM，数字不以 0 开头）");
  for (const char* v : {"1", "9600", "2147483647"}) expectCase(base, s + "baudRate", J(v), "<valid>");
  for (const char* v : {"0", "-9600", "2147483648", "18446744073709551615", "18446744073709551616", "true"})
    expectCase(base, s + "baudRate", J(v), at + "baudRate");
  CHECK_EQ(errorMessage(serialWith("baudRate", 0)), "应在 1 到 2147483647 之间");
  for (const char* v : {"5", "6", "7", "8"}) expectCase(base, s + "dataBits", J(v), "<valid>");
  for (const char* v : {"4", "9", "0", "-8"}) expectCase(base, s + "dataBits", J(v), at + "dataBits");
  CHECK_EQ(errorMessage(serialWith("dataBits", 9)), "应在 5 到 8 之间");
  for (const char* v : {"none", "odd", "even", "mark", "space"}) expectCase(base, s + "parity", v, "<valid>");
  for (const char* v : {"None", "EVEN", "n", ""}) expectCase(base, s + "parity", v, at + "parity");
  CHECK_EQ(errorMessage(serialWith("parity", "None")), "应为 none、odd、even、mark 或 space");
  for (const char* v : {"none", "hardware", "software"}) expectCase(base, s + "flowControl", v, "<valid>");
  for (const char* v : {"rtscts", "xonxoff", "Hardware", ""}) expectCase(base, s + "flowControl", v, at + "flowControl");
  // stopBits is the JSON number 1, 1.5 or 2, however the number is written.
  for (const char* v : {"1", "2", "1.0", "2.0", "10e-1", "2e0"}) expectCase(base, s + "stopBits", J(v), "<valid>");
  for (const char* v : {"0", "3", "-1", "1.4999", "\"1\"", "\"1.5\"", "true", "null"})
    expectCase(base, s + "stopBits", J(v), at + "stopBits");
  CHECK_EQ(errorMessage(serialWith("stopBits", 3)), "应为数字 1、1.5 或 2");
  // 5 data bits take 1 or 1.5 stop bits; 6..8 data bits take 1 or 2.
  const Json five = serialWith("dataBits", 5);
  for (const char* v : {"1", "1.5"}) expectCase(five, s + "stopBits", J(v), "<valid>");
  CHECK_EQ(errorMessage(with(five, s + "stopBits", 2)), "5 位数据位不能使用 2 位停止位");
  for (int bits : {6, 7, 8}) {
    const Json doc = serialWith("dataBits", bits);
    expectCase(doc, s + "stopBits", 2, "<valid>");
    expectCase(doc, s + "stopBits", 1.5, at + "stopBits");
    CHECK_EQ(errorMessage(with(doc, s + "stopBits", 1.5)), "1.5 位停止位只能用于 5 位数据位");
  }
  for (const char* m : {"portName", "baudRate", "dataBits", "parity", "stopBits", "flowControl"}) {
    const Json doc = without(base, s + m);
    CHECK_EQ(errorPath(doc) + " " + errorMessage(doc), at + m + " 缺少必填字段");
  }
  Project p;
  CHECK(!parseProject(serialWith("stopBits", J("2.0")), p));
  CHECK_EQ(toJson(p).at("channels").at(5).at("settings").at("stopBits").dump(), "2");
}

EDT_TEST(tcp_settings_ranges) {
  const Json base = full();
  const std::string host = "/channels/1/settings/host";
  for (const char* v : {"plc", "PLC", "plc-1.local", "a_b.example", "10.0.0.1", "::1", "fe80::1"})
    expectCase(base, host, v, "<valid>");
  for (const char* v : {"", "bad host", "-plc", "plc-", "a..b", "plc.", ".plc", "[::1]", "fe80::1%3", "plc:502", "主机",
                        "http://plc"})
    expectCase(base, host, v, "channels[1].settings.host");
  CHECK_EQ(errorMessage(with(base, host, "")), "不能为空");
  CHECK_EQ(errorMessage(with(base, host, "bad host")), "不是有效的主机名或 IP 地址");
  // At most 253 characters in labels of at most 63.
  const std::string label = repeat("a", 63);
  const std::string longest = label + "." + label + "." + label + "." + repeat("b", 61);
  CHECK_EQ(longest.size(), size_t(253));
  expectCase(base, host, longest, "<valid>");
  expectCase(base, host, longest + "b", "channels[1].settings.host");
  CHECK_EQ(errorMessage(with(base, host, longest + "b")), "不能超过 253 个字符");
  expectCase(base, host, repeat("a", 64), "channels[1].settings.host");
  const std::string port = "/channels/1/settings/port";
  for (const char* v : {"1", "502", "65535"}) expectCase(base, port, J(v), "<valid>");
  for (const char* v : {"0", "65536", "-1"}) expectCase(base, port, J(v), "channels[1].settings.port");
  CHECK_EQ(errorMessage(with(base, port, 0)), "应在 1 到 65535 之间");
  const std::string timeout = "/channels/1/settings/connectTimeoutMs";
  for (const char* v : {"1", "60000"}) expectCase(base, timeout, J(v), "<valid>");
  for (const char* v : {"0", "60001"}) expectCase(base, timeout, J(v), "channels[1].settings.connectTimeoutMs");
  CHECK_EQ(errorMessage(with(base, timeout, 60001)), "应在 1 到 60000 之间");
  for (const std::string& m : {host, port, timeout}) CHECK_EQ(errorMessage(without(base, m)), "缺少必填字段");

  const std::string local = "/channels/2/settings/localAddress";
  for (const char* v : {"127.0.0.1", "0.0.0.0", "::", "::1", "192.168.1.20"}) expectCase(base, local, v, "<valid>");
  for (const char* v : {"localhost", "plc.local", "", "0.0.0", "256.0.0.1", "::1%1"})
    expectCase(base, local, v, "channels[2].settings.localAddress");
  CHECK_EQ(errorMessage(with(base, local, "localhost")), "应为 IP 地址，如 127.0.0.1、0.0.0.0 或 ::");
  const std::string localPort = "/channels/2/settings/localPort";
  for (const char* v : {"0", "65535"}) expectCase(base, localPort, J(v), "<valid>");
  for (const char* v : {"-1", "65536"}) expectCase(base, localPort, J(v), "channels[2].settings.localPort");
  EXPECT_PATH(without(base, localPort), "channels[2].settings.localPort");
  // Settings are read for the declared type.
  EXPECT_PATH(with(base, "/channels/2/type", "tcpClient"), "channels[2].settings.localAddress");
  EXPECT_PATH(with(base, "/channels/2/type", "TCP"), "channels[2].type");
  CHECK_EQ(errorMessage(with(base, "/channels/2/type", "TCP")), "应为 serial、tcpClient、tcpServer、udp、jlinkRtt 或 canFd");
  EXPECT_PATH(without(base, "/channels/2/settings"), "channels[2].settings");
}

EDT_TEST(udp_remote_pair) {
  const Json base = full();
  const std::string s = "/channels/3/settings/";
  const std::string at = "channels[3].settings.";
  // The remote address and port are both set or both absent.
  EXPECT_VALID(without(without(base, s + "remoteAddress"), s + "remotePort"));
  EXPECT_PATH(without(base, s + "remotePort"), at + "remotePort");
  CHECK_EQ(errorMessage(without(base, s + "remotePort")), "设置远端地址时必须同时设置远端端口");
  EXPECT_PATH(without(base, s + "remoteAddress"), at + "remoteAddress");
  CHECK_EQ(errorMessage(without(base, s + "remoteAddress")), "设置远端端口时必须同时设置远端地址");
  // null counts as absent for both members, "" as absent for the address.
  expectCase(base, s + "remotePort", J("null"), at + "remotePort");
  expectCase(base, s + "remoteAddress", "", at + "remoteAddress");
  expectCase(base, s + "remoteAddress", J("null"), at + "remoteAddress");
  for (const char* address : {"\"\"", "null"}) {
    const Json doc = with(with(base, s + "remoteAddress", J(address)), s + "remotePort", J("null"));
    Project p;
    CHECK(!parseProject(doc, p));
    const auto& udp = std::get<UdpSettings>(p.channels[3].settings);
    CHECK(!udp.hasRemote());
    CHECK_EQ(udp.remotePort, uint16_t(0));
    CHECK_EQ(toJson(p.channels[3].settings).dump(), R"({"localAddress":"::","localPort":9000})");
  }
  EXPECT_VALID(with(without(base, s + "remotePort"), s + "remoteAddress", ""));
  for (const char* v : {"1", "65535"}) expectCase(base, s + "remotePort", J(v), "<valid>");
  for (const char* v : {"0", "65536", "9001.0", "\"9001\""}) expectCase(base, s + "remotePort", J(v), at + "remotePort");
  for (const char* v : {"255.255.255.255", "ff02::1", "plc", "10.0.0.255"})
    expectCase(base, s + "remoteAddress", v, "<valid>");
  for (const char* v : {"bad host", "plc:9001", "-plc"}) expectCase(base, s + "remoteAddress", v, at + "remoteAddress");
  expectCase(base, s + "remoteAddress", 5, at + "remoteAddress");
  CHECK_EQ(errorMessage(with(base, s + "remoteAddress", 5)), "应为字符串");
  // The local members are required and the local address is an IP literal.
  expectCase(base, s + "localAddress", "plc.local", at + "localAddress");
  expectCase(base, s + "localPort", 65536, at + "localPort");
  expectCase(base, s + "localPort", 0, "<valid>");
  EXPECT_PATH(without(base, s + "localAddress"), at + "localAddress");
  EXPECT_PATH(without(base, s + "localPort"), at + "localPort");
  Project p;
  CHECK(!parseProject(base, p));
  const auto& udp = std::get<UdpSettings>(p.channels[3].settings);
  CHECK(udp.hasRemote());
  CHECK_EQ(udp.remoteAddress, "plc-2.local");
  CHECK_EQ(udp.remotePort, uint16_t(9001));
}

EDT_TEST(rtt_modes_validate_fields_and_keep_only_the_selected_transport_settings) {
  const Json base = full();
  const std::string usb = "/channels/6/settings/";
  const std::string usbPath = "channels[6].settings.";
  const std::string bridge = "/channels/7/settings/";
  const std::string bridgePath = "channels[7].settings.";
  for (const char* field : {"mode", "device", "interface", "speedKHz", "connectTimeoutMs"})
    EXPECT_PATH(without(base, usb + field), usbPath + field);
  for (const char* field : {"mode", "host", "port", "connectTimeoutMs"})
    EXPECT_PATH(without(base, bridge + field), bridgePath + field);
  EXPECT_PATH(with(base, usb + "port", 19021), usbPath + "port");
  EXPECT_PATH(with(base, bridge + "device", "STM32H743ZI"), bridgePath + "device");
  EXPECT_PATH(with(base, usb + "mode", "automatic"), usbPath + "mode");
  for (const char* device : {"", "-NoGui", "M4\nexit", "M4\" -if JTAG", "Chip name", "../script"})
    expectCase(base, usb + "device", device, usbPath + "device");
  EXPECT_VALID(with(base, usb + "device", "Cortex-M0+"));
  EXPECT_VALID(with(base, usb + "device", std::string(128, 'X')));
  EXPECT_PATH(with(base, usb + "device", std::string(129, 'X')), usbPath + "device");
  EXPECT_VALID(with(base, usb + "interface", "JTAG"));
  EXPECT_PATH(with(base, usb + "interface", "swd"), usbPath + "interface");
  EXPECT_PATH(with(base, usb + "speedKHz", 0), usbPath + "speedKHz");
  EXPECT_VALID(with(base, usb + "speedKHz", 100000));
  EXPECT_PATH(with(base, usb + "speedKHz", 100001), usbPath + "speedKHz");
  for (const char* sn : {"", "0", "00000", "123 45", "4294967296", "00000000001"})
    expectCase(base, usb + "serialNumber", sn, usbPath + "serialNumber");
  EXPECT_PATH(with(base, usb + "serialNumber", 12345), usbPath + "serialNumber");
  EXPECT_VALID(with(base, usb + "serialNumber", "4294967295"));
  for (const char* addr : {"", "20000400", "0x", "0x123456789", "0x20000000 0x0", "0x20000000  0x100", "0x20000400;g"})
    expectCase(base, usb + "rttAddress", addr, usbPath + "rttAddress");
  EXPECT_VALID(with(base, usb + "rttAddress", "0x20000400"));
  EXPECT_VALID(with(base, usb + "rttAddress", "0x24000000 0x80000"));
  EXPECT_VALID(with(base, bridge + "rttAddress", "0x20000400"));
  EXPECT_PATH(with(base, bridge + "host", "http://localhost"), bridgePath + "host");
  EXPECT_PATH(with(base, bridge + "port", 0), bridgePath + "port");
  EXPECT_PATH(with(base, bridge + "connectTimeoutMs", 60001), bridgePath + "connectTimeoutMs");
  EXPECT_PATH(with(base, usb + "connectTimeoutMs", 0), usbPath + "connectTimeoutMs");

  const Json autoProbe = without(base, usb + "serialNumber");
  Project project;
  CHECK(!parseProject(autoProbe, project));
  CHECK_EQ(toJson(project).dump(), autoProbe.dump());
  CHECK_EQ(project.channels[6].type(), ChannelType::JLinkRtt);
  CHECK(std::get<JLinkRttSettings>(project.channels[6].settings).serialNumber.empty());
  EXPECT_VALID(with(base, "/uiState/selectedChannelId", "ch-rtt-probe"));
}

EDT_TEST(preset_rules) {
  const Json base = full();
  expectCase(base, "/presets/0/encoding", "HEX", "presets[0].encoding");
  CHECK_EQ(errorMessage(with(base, "/presets/0/encoding", "HEX")), "应为 hex、base64 或 text");
  EXPECT_PATH(without(base, "/presets/0/encoding"), "presets[0].encoding");
  EXPECT_PATH(without(base, "/presets/0/data"), "presets[0].data");
  // data must decode under its encoding (core/bytes.h rules); text takes any string.
  for (const char* v : {"", "00", " 01\t02\r\n03 ", "0a0B ff"}) expectCase(base, "/presets/0/data", v, "<valid>");
  for (const char* v : {"0FF", "0x01", "0G", "01,02"}) expectCase(base, "/presets/0/data", v, "presets[0].data");
  std::string hexError;
  CHECK(!bytes::parseHex("0FF", &hexError));
  CHECK_EQ(errorMessage(with(base, "/presets/0/data", "0FF")), "无法按 Hex 解码：" + hexError);
  for (const char* v : {"", "AA==", "AQMAAAAC"}) expectCase(base, "/presets/1/data", v, "<valid>");
  for (const char* v : {"AQM", "AQMA AAAC", "AQ=A", "AB=="}) expectCase(base, "/presets/1/data", v, "presets[1].data");
  std::string base64Error;
  CHECK(!bytes::parseBase64("AQM", &base64Error));
  CHECK_EQ(errorMessage(with(base, "/presets/1/data", "AQM")), "无法按 Base64 解码：" + base64Error);
  expectCase(base, "/presets/2/data", "0FF", "<valid>");
  expectCase(base, "/presets/2/encoding", "hex", "presets[2].data");
  // At most 1 MiB after decoding, whatever the encoded length; text counts UTF-8 bytes.
  const std::string tooBig = "解码后为 1048577 字节，超过 1 MiB（1048576 字节）上限";
  EXPECT_VALID(with(base, "/presets/2/data", std::string(kMaxPresetBytes, 'a')));
  const Json textOver = with(base, "/presets/2/data", std::string(kMaxPresetBytes + 1, 'a'));
  EXPECT_PATH(textOver, "presets[2].data");
  CHECK_EQ(errorMessage(textOver), tooBig);
  EXPECT_VALID(with(base, "/presets/2/data", repeat("中", 349525)));  // 1048575 bytes
  EXPECT_PATH(with(base, "/presets/2/data", repeat("中", 349526)), "presets[2].data");
  const std::vector<uint8_t> max(kMaxPresetBytes), over(kMaxPresetBytes + 1);
  EXPECT_VALID(with(base, "/presets/1/data", bytes::toBase64(max)));
  const Json base64Over = with(base, "/presets/1/data", bytes::toBase64(over));
  EXPECT_PATH(base64Over, "presets[1].data");
  CHECK_EQ(errorMessage(base64Over), tooBig);
  EXPECT_VALID(with(base, "/presets/0/data", bytes::toHex(max, false)));
  EXPECT_VALID(with(base, "/presets/0/data", bytes::toHex(max)));  // the spaces do not count
  EXPECT_PATH(with(base, "/presets/0/data", bytes::toHex(over)), "presets[0].data");
  // channelId is optional: absent or null means unbound; "" is rejected with a hint.
  Project p;
  CHECK(!parseProject(with(base, "/presets/0/channelId", J("null")), p));
  CHECK_EQ(p.presets[0].channelId, "");
  CHECK_EQ(toJson(p).dump(), without(base, "/presets/0/channelId").dump());
  expectCase(base, "/presets/0/channelId", "", "presets[0].channelId");
  CHECK_EQ(errorMessage(with(base, "/presets/0/channelId", "")), "不能为空字符串；不绑定通道时请省略该字段或设为 null");
  expectCase(base, "/presets/1/channelId", "ch-udp-rx", "<valid>");
  expectCase(base, "/presets/1/channelId", "ch-gone", "presets[1].channelId");
  CHECK_EQ(errorMessage(with(base, "/presets/1/channelId", "ch-gone")), "通道 “ch-gone” 不存在");
  expectCase(base, "/presets/1/channelId", 3, "presets[1].channelId");
  CHECK_EQ(errorMessage(with(base, "/presets/1/channelId", 3)), "应为字符串");
}

EDT_TEST(filter_rules) {
  const Json base = full();
  for (const char* v : {"rx", "tx", "both"}) expectCase(base, "/filters/0/direction", v, "<valid>");
  for (const char* v : {"RX", "in", "", "all"}) expectCase(base, "/filters/0/direction", v, "filters[0].direction");
  expectCase(base, "/filters/0/direction", 1, "filters[0].direction");
  CHECK_EQ(errorMessage(with(base, "/filters/0/direction", "in")), "应为 rx、tx 或 both");
  EXPECT_PATH(without(base, "/filters/0/direction"), "filters[0].direction");
  // Without channelId (absent or null) the filter applies to every channel.
  for (const char* v : {"ch-gone", ""}) expectCase(base, "/filters/1/channelId", v, "filters[1].channelId");
  expectCase(base, "/filters/1/channelId", J("null"), "<valid>");
  expectCase(base, "/filters/1/channelId", "ch-udp-rx", "<valid>");
  expectCase(base, "/filters/0/channelId", "ch-old", "<valid>");
  Project p;
  CHECK(!parseProject(with(base, "/filters/1/channelId", J("null")), p));
  CHECK_EQ(p.filters[1].channelId, "");
  CHECK_EQ(p.filters[1].direction, FilterDirection::Tx);
}

EDT_TEST(parser_rules) {
  const Json base = full();
  // modbusRtu needs a serial channel with 8 data bits; modbusTcp a TCP client or server.
  EXPECT_PATH(with(base, "/channels/0/settings/dataBits", 7), "parsers[0].protocol");
  CHECK_EQ(errorMessage(with(base, "/channels/0/settings/dataBits", 7)), "modbusRtu 只能绑定 8 位数据位的串口通道");
  for (const char* v : {"ch-udp", "ch-old", "ch-client", "ch-server", "ch-rtt-probe", "ch-rtt-bridge"})
    expectCase(base, "/parsers/0/channelId", v, "parsers[0].protocol");
  CHECK_EQ(errorMessage(with(base, "/parsers/0/protocol", "modbusTcp")), "modbusTcp 只能绑定 TCP 客户端或 TCP 服务器通道");
  expectCase(base, "/parsers/1/protocol", "modbusRtu", "parsers[1].protocol");
  expectCase(base, "/parsers/1/channelId", "ch-server", "<valid>");
  for (const char* v : {"ch-udp", "ch-udp-rx", "ch-old", "ch-rtt-probe", "ch-rtt-bridge"})
    expectCase(base, "/parsers/1/channelId", v, "parsers[1].protocol");
  // At most one parser per channel; the later parser is reported.
  const Json third = J(R"({"id": "par-3", "channelId": "ch-serial", "protocol": "modbusRtu"})");
  EXPECT_PATH(with(base, "/parsers/2", third), "parsers[2].channelId");
  CHECK_EQ(errorMessage(with(base, "/parsers/2", third)), "通道 “ch-serial” 已绑定解析 “par-1”，每个通道最多一个解析");
  EXPECT_PATH(with(base, "/parsers/1/channelId", "ch-serial"), "parsers[1].protocol");  // compatibility first
  EXPECT_VALID(with(base, "/parsers/2", J(R"({"id": "par-3", "channelId": "ch-server", "protocol": "modbusTcp"})")));
  // channelId is required and must name a channel.
  for (const char* v : {"ch-gone", ""}) expectCase(base, "/parsers/0/channelId", v, "parsers[0].channelId");
  CHECK_EQ(errorMessage(with(base, "/parsers/0/channelId", "")), "不能为空");
  CHECK_EQ(errorMessage(with(base, "/parsers/0/channelId", "ch-gone")), "通道 “ch-gone” 不存在");
  expectCase(base, "/parsers/0/channelId", J("null"), "parsers[0].channelId");
  EXPECT_PATH(without(base, "/parsers/0/channelId"), "parsers[0].channelId");
  expectCase(base, "/parsers/0/protocol", "modbus", "parsers[0].protocol");
  CHECK_EQ(errorMessage(with(base, "/parsers/0/protocol", "modbus")), "应为 modbusRtu 或 modbusTcp");
  EXPECT_PATH(without(base, "/parsers/0/protocol"), "parsers[0].protocol");
}

EDT_TEST(ui_state_and_required_lists) {
  const Json base = full();
  EXPECT_VALID(with(base, "/uiState", J("{}")));
  EXPECT_VALID(with(base, "/uiState/selectedChannelId", J("null")));
  expectCase(base, "/uiState/selectedChannelId", "ch-old", "<valid>");
  for (const char* v : {"", "ch-gone"}) expectCase(base, "/uiState/selectedChannelId", v, "uiState.selectedChannelId");
  CHECK_EQ(errorMessage(with(base, "/uiState/selectedChannelId", "ch-gone")), "通道 “ch-gone” 不存在");
  const Json noUi = without(base, "/uiState");
  CHECK_EQ(errorPath(noUi) + " " + errorMessage(noUi), "uiState 缺少必填字段");
  const Json nullUi = with(base, "/uiState", J("null"));
  CHECK_EQ(errorPath(nullUi) + " " + errorMessage(nullUi), "uiState 应为对象");
  for (const char* list : {"channels", "presets", "filters", "parsers"}) {
    const Json doc = without(base, std::string("/") + list);
    CHECK_EQ(errorPath(doc) + " " + errorMessage(doc), std::string(list) + " 缺少必填字段");
  }
  Project p;
  CHECK(!parseProject(with(base, "/uiState", J("{}")), p));
  CHECK_EQ(p.uiState.selectedChannelId, "");
  CHECK_EQ(toJson(p).at("uiState").dump(), "{}");
}

EDT_TEST(dangling_references) {
  // Channels removed from the document without their references: each reference is reported.
  Json doc = full();
  doc["channels"].erase(size_t(1));  // ch-client
  EXPECT_PATH(doc, "filters[1].channelId");
  doc["filters"].erase(size_t(1));
  EXPECT_PATH(doc, "parsers[1].channelId");
  CHECK_EQ(errorMessage(doc), "通道 “ch-client” 不存在");
  doc["parsers"].erase(size_t(1));
  EXPECT_VALID(doc);
  doc["channels"].erase(size_t(0));  // ch-serial
  EXPECT_PATH(doc, "presets[0].channelId");
  doc["presets"].erase(size_t(0));
  EXPECT_PATH(doc, "parsers[0].channelId");
  doc["parsers"].erase(size_t(0));
  EXPECT_PATH(doc, "uiState.selectedChannelId");
  doc = without(doc, "/uiState/selectedChannelId");
  EXPECT_VALID(doc);
}

EDT_TEST(parse_channel_definition) {
  const Json body = J(R"({"expectedRevision": 7, "displayName": "新串口", "type": "serial", "settings": {
    "portName": "COM7", "baudRate": 9600, "dataBits": 8, "parity": "none", "stopBits": 2, "flowControl": "software"}})");
  Channel c;
  c.id = "ch-0001";
  CHECK(!parseChannelDefinition(body, c));
  CHECK_EQ(c.id, "ch-0001");  // the engine assigns IDs
  CHECK_EQ(c.displayName, "新串口");
  CHECK_EQ(c.type(), ChannelType::Serial);
  CHECK_EQ(toJson(c).dump(), R"({"id":"ch-0001","displayName":"新串口","type":"serial","settings":{"portName":"COM7",)"
                             R"("baudRate":9600,"dataBits":8,"parity":"none","stopBits":2,"flowControl":"software"}})");
  CHECK_EQ(toJson(c.settings).dump(), body.at("settings").dump());
  // expectedRevision is optional here and not checked (the engine checks it).
  CHECK(!parseChannelDefinition(without(body, "/expectedRevision"), c));
  CHECK(!parseChannelDefinition(with(body, "/expectedRevision", "x"), c));

  const auto errorText = [](const Json& b) {
    Channel out;
    const auto err = parseChannelDefinition(b, out);
    return err ? err->path + " " + err->message : std::string("<valid>");
  };
  CHECK_EQ(errorText(with(body, "/settings/baudRate", 0)), "settings.baudRate 应在 1 到 2147483647 之间");
  CHECK_EQ(errorText(with(body, "/settings/stopBits", 1.5)), "settings.stopBits 1.5 位停止位只能用于 5 位数据位");
  CHECK_EQ(errorText(with(body, "/id", "ch-1")), "id 未知字段");
  CHECK_EQ(errorText(with(body, "/displayName", repeat("a", 201))), "displayName 不能超过 200 个字符");
  CHECK_EQ(errorText(without(body, "/settings")), "settings 缺少必填字段");
  CHECK_EQ(errorText(without(body, "/type")), "type 缺少必填字段");
  CHECK_EQ(errorText(without(body, "/displayName")), "displayName 缺少必填字段");
  CHECK_EQ(errorText(with(body, "/type", "tcpClient")), "settings.portName 未知字段");
  CHECK_EQ(errorText(with(body, "/type", "TCP")), "type 应为 serial、tcpClient、tcpServer、udp、jlinkRtt 或 canFd");
  CHECK_EQ(errorText(with(body, "/settings", J("null"))), "settings 应为对象");
  CHECK_EQ(errorText(J("[]")), " 请求体应为 JSON 对象");

  // On error the channel keeps its old name and settings.
  const std::string before = toJson(c).dump();
  CHECK(parseChannelDefinition(with(with(body, "/displayName", "改名"), "/settings/baudRate", 0), c).has_value());
  CHECK(parseChannelDefinition(J("null"), c).has_value());
  CHECK_EQ(toJson(c).dump(), before);

  const Json udpBody = J(R"({"displayName": "", "type": "udp", "settings": {"localAddress": "0.0.0.0",
    "localPort": 0, "remoteAddress": null, "remotePort": null}})");
  Channel u;
  CHECK(!parseChannelDefinition(udpBody, u));
  CHECK_EQ(u.type(), ChannelType::Udp);
  CHECK(!std::get<UdpSettings>(u.settings).hasRemote());
  CHECK_EQ(toJson(u.settings).dump(), R"({"localAddress":"0.0.0.0","localPort":0})");
}

EDT_TEST(apply_settings_update) {
  Project p;
  CHECK(!parseProject(full(), p));
  const std::string original = toJson(p).dump();
  struct Case {
    const char* body;
    const char* path;
  };
  // Each body fails at the given relative path and leaves the project as it was, also when
  // earlier members of the body were valid.
  const Case failing[] = {
      {R"({"filters": [{"id": "f", "name": "", "direction": "up"}]})", "filters[0].direction"},
      {R"({"presets": [{"id": "a", "name": "", "encoding": "text", "data": "x"},
                       {"id": "b", "name": "", "encoding": "base64", "data": ""},
                       {"id": "c", "name": "", "encoding": "hex", "data": "zz"}]})", "presets[2].data"},
      {R"({"presets": [{"id": "a", "name": "", "encoding": "hex", "data": "", "channelId": "ch-gone"}]})",
       "presets[0].channelId"},
      {R"({"parsers": [{"id": "x", "channelId": "ch-udp", "protocol": "modbusTcp"}]})", "parsers[0].protocol"},
      {R"({"parsers": [{"id": "x", "channelId": "ch-server", "protocol": "modbusTcp"},
                       {"id": "y", "channelId": "ch-server", "protocol": "modbusTcp"}]})", "parsers[1].channelId"},
      {R"({"filters": [{"id": "f", "name": "", "direction": "rx"}, {"id": "f", "name": "", "direction": "tx"}]})",
       "filters[1].id"},
      {R"({"uiState": {"selectedChannelId": "ch-gone"}})", "uiState.selectedChannelId"},
      {R"({"uiState": {"other": 1}})", "uiState.other"},
      {R"({"projectName": null})", "projectName"},
      {R"({"projectName": "新名字", "presets": [], "filters": [{"id": "f", "name": "", "direction": "up"}]})",
       "filters[0].direction"},
      {R"({"projectName": "新名字", "parsers": [], "uiState": {"selectedChannelId": "ch-gone"}})",
       "uiState.selectedChannelId"},
      {R"({"presets": {}})", "presets"},
      {R"({"presets": [], "channels": []})", "channels"},
      {R"({"projectName": "x", "projectId": "y"})", "projectId"},
      {R"({"schemaVersion": 1, "uiState": {}})", "schemaVersion"},
      {R"({})", ""},
      {R"({"expectedRevision": 3})", ""},
      {R"([])", ""},
      {R"("presets")", ""},
  };
  for (const Case& c : failing) {
    const auto err = applySettingsUpdate(J(c.body), p);
    CHECK_EQ(std::string(c.body) + " -> " + (err ? err->path : "<valid>"), std::string(c.body) + " -> " + c.path);
    CHECK_EQ(toJson(p).dump(), original);
  }
  const auto updateMessage = [&p](const char* body) {
    const auto err = applySettingsUpdate(J(body), p);
    return err ? err->message : std::string("<valid>");
  };
  CHECK_EQ(updateMessage("{}"), "至少需要 projectName、presets、filters、parsers、multiSend、uiState 中的一项");
  CHECK_EQ(updateMessage("[]"), "请求体应为 JSON 对象");
  CHECK_EQ(updateMessage(failing[5].body), "ID “f” 重复");
  CHECK_EQ(updateMessage(failing[2].body), "通道 “ch-gone” 不存在");

  // A body replaces only the lists it names; expectedRevision is skipped.
  const Json one = J(R"({"expectedRevision": 5, "presets": [{"id": "only", "name": "唯一", "encoding": "base64",
    "data": "AA==", "channelId": "ch-udp"}]})");
  CHECK(!applySettingsUpdate(one, p));
  CHECK_EQ(p.presets.size(), size_t(1));
  CHECK_EQ(toJson(p).at("presets").dump(), one.at("presets").dump());
  CHECK_EQ(p.projectName, "产线调试");
  CHECK_EQ(p.filters.size(), size_t(2));
  CHECK_EQ(p.parsers.size(), size_t(2));
  CHECK_EQ(p.uiState.selectedChannelId, "ch-serial");
  CHECK(!applySettingsUpdate(J(R"({"projectName": "", "filters": [], "parsers": [], "uiState": {}})"), p));
  CHECK_EQ(p.projectName, "");
  CHECK(p.filters.empty());
  CHECK(p.parsers.empty());
  CHECK_EQ(p.uiState.selectedChannelId, "");
  CHECK_EQ(p.presets.size(), size_t(1));
  CHECK_EQ(p.channels.size(), size_t(8));
  CHECK_EQ(p.projectId, "prj-7f3a");
  CHECK(!validate(p));
  Project again;
  CHECK(!parseProject(toJson(p), again));
  CHECK_EQ(toJson(again).dump(), toJson(p).dump());
}

EDT_TEST(validate_model_built_in_code) {
  Project base;
  CHECK(!parseProject(full(), base));
  CHECK(!validate(base));
  const auto pathOf = [](const Project& p) {
    const auto err = validate(p);
    return err ? err->path + " " + err->message : std::string("<valid>");
  };
  Project p = base;
  p.channels[4].id = "ch-udp";
  CHECK_EQ(pathOf(p), "channels[4].id ID “ch-udp” 重复");
  p = base;
  p.parsers[0].id = "par-2";
  CHECK_EQ(pathOf(p), "parsers[1].id ID “par-2” 重复");
  p = base;
  p.presets[2].channelId = "ch-gone";
  CHECK_EQ(pathOf(p), "presets[2].channelId 通道 “ch-gone” 不存在");
  p = base;
  p.filters[0].channelId = "ch-gone";
  CHECK_EQ(pathOf(p), "filters[0].channelId 通道 “ch-gone” 不存在");
  p = base;
  p.uiState.selectedChannelId = "ch-gone";
  CHECK_EQ(pathOf(p), "uiState.selectedChannelId 通道 “ch-gone” 不存在");

  // Parser compatibility follows the channel's current settings.
  p = base;
  p.parsers[1].channelId = "ch-serial";
  CHECK_EQ(pathOf(p), "parsers[1].protocol modbusTcp 只能绑定 TCP 客户端或 TCP 服务器通道");
  p = base;
  std::get<SerialSettings>(p.channels[0].settings).dataBits = 7;
  CHECK_EQ(pathOf(p), "parsers[0].protocol modbusRtu 只能绑定 8 位数据位的串口通道");
  p = base;
  UdpSettings udp;
  udp.localAddress = "0.0.0.0";
  p.channels[1].settings = udp;  // ch-client is no longer a TCP channel
  CHECK_EQ(pathOf(p), "parsers[1].protocol modbusTcp 只能绑定 TCP 客户端或 TCP 服务器通道");
  p = base;
  Parser second = p.parsers[0];
  second.id = "par-x";
  p.parsers.push_back(second);
  CHECK_EQ(pathOf(p), "parsers[2].channelId 通道 “ch-serial” 已绑定解析 “par-1”，每个通道最多一个解析");
  p.parsers.pop_back();
  CHECK_EQ(pathOf(p), "<valid>");
}

EDT_TEST(remove_channel_clears_references) {
  Project p;
  CHECK(!parseProject(full(), p));
  p.presets[1].channelId = "ch-udp";
  removeChannel(p, "ch-serial");
  CHECK_EQ(p.channels.size(), size_t(7));
  CHECK_EQ(p.channels[0].id, "ch-client");
  CHECK_EQ(p.channels[4].id, "ch-old");  // the order is kept
  CHECK_EQ(p.presets.size(), size_t(3));
  CHECK_EQ(p.presets[0].channelId, "");  // unbound, not removed
  CHECK_EQ(p.presets[1].channelId, "ch-udp");
  CHECK_EQ(p.filters[1].channelId, "ch-client");
  CHECK_EQ(p.parsers.size(), size_t(1));
  CHECK_EQ(p.parsers[0].id, "par-2");
  CHECK_EQ(p.uiState.selectedChannelId, "");
  CHECK(!validate(p));
  p.uiState.selectedChannelId = "ch-udp";
  removeChannel(p, p.channels[0].id);  // the id is a view into the channel being removed
  CHECK_EQ(p.channels.size(), size_t(6));
  CHECK_EQ(p.channels[0].id, "ch-server");
  CHECK_EQ(p.filters[1].channelId, "");
  CHECK(p.parsers.empty());
  CHECK_EQ(p.uiState.selectedChannelId, "ch-udp");
  const std::string before = toJson(p).dump();
  removeChannel(p, "ch-gone");
  removeChannel(p, "");
  CHECK_EQ(toJson(p).dump(), before);
  Project again;
  CHECK(!parseProject(toJson(p), again));
  CHECK_EQ(toJson(again).dump(), before);
}

EDT_TEST(ip_literals_and_host_names) {
  for (const char* s : {"0.0.0.0", "127.0.0.1", "255.255.255.255", "::", "::1", "1::", "fe80::1", "FE80::ABCD",
                        "2001:db8::8a2e:370:7334", "1:2:3:4:5:6:7:8", "1:2:3:4:5:6:7::", "::ffff:192.168.1.1",
                        "1:2:3:4:5:6:1.2.3.4", "0:0:0:0:0:0:0:0"})
    CHECK_EQ(verdict(isIpLiteral, s), std::string(s) + ": yes");
  for (const char* s : {"", "1.2.3", "1.2.3.4.5", "256.0.0.1", "01.2.3.4", "1.2.3.04", "1..2.3", "1.2.3.4.",
                        " 1.2.3.4", "1.2.3.4 ", "1234.1.1.1", ":::", "1:::2", "1::2::3", ":1:2:3:4:5:6:7",
                        "1:2:3:4:5:6:7:", "1:2:3:4:5:6:7", "1:2:3:4:5:6:7:8:9", "1:2:3:4::5:6:7:8", "12345::",
                        "::g", "fe80::1%3", "[::1]", "::1.2.3", "::1.2.3.4:1", "1.2.3.4::", "1:2:3:4:5:6:7:1.2.3.4",
                        "localhost", "1.2.3.4:80"})
    CHECK_EQ(verdict(isIpLiteral, s), std::string(s) + ": no");
  const std::string label = repeat("a", 63);
  const std::string longest = label + "." + label + "." + label + "." + repeat("b", 61);  // 253 characters
  for (const std::string& s : {std::string("localhost"), std::string("a"), std::string("plc-1.local"),
                               std::string("a_b"), std::string("xn--fiqs8s"), std::string("UPPER.Case"),
                               std::string("1.2.3.4"), std::string("::1"), label, label + "." + label, longest})
    CHECK_EQ(verdict(isHostName, s), s + ": yes");
  for (const std::string& s : {std::string(""), std::string("-a"), std::string("a-"), std::string("a..b"),
                               std::string(".a"), std::string("a."), std::string("a b"), std::string("主机"),
                               std::string("a:b"), std::string("1.2.3.4:80"), std::string("a/b"),
                               std::string("fe80::1%3"), std::string("a.-b"), std::string("a.b-"), label + "a",
                               longest + "b"})
    CHECK_EQ(verdict(isHostName, s), s + ": no");
}

// ---------------------------------------------------------------------------
// File tests. Each one works in its own fresh directory under GetTempPathW.

namespace {

// A new empty directory under the temp path, removed with its contents on destruction.
class TempDir {
 public:
  TempDir() {
    static int counter = 0;
    wchar_t base[MAX_PATH + 1] = {};
    const DWORD n = GetTempPathW(MAX_PATH + 1, base);
    if (n == 0 || n > MAX_PATH) FAIL("GetTempPathW failed");
    path_ = std::wstring(base, n) + L"edt-test-project-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
            std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(++counter);
    if (!CreateDirectoryW(path_.c_str(), nullptr)) FAIL("CreateDirectoryW failed for " + str::narrow(path_));
    path_ += L'\\';
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  ~TempDir() {
    for (const std::wstring& name : entries()) {
      const std::wstring f = path_ + name;
      SetFileAttributesW(f.c_str(), FILE_ATTRIBUTE_NORMAL);
      if (!DeleteFileW(f.c_str())) RemoveDirectoryW(f.c_str());
    }
    RemoveDirectoryW(path_.c_str());
  }

  const std::wstring& path() const { return path_; }  // ends with a backslash
  std::wstring file(const std::wstring& name) const { return path_ + name; }

  // Sorted entry names joined with ", " ("" for an empty directory).
  std::string names() const {
    std::vector<std::string> list;
    for (const std::wstring& name : entries()) list.push_back(str::narrow(name));
    std::sort(list.begin(), list.end());
    std::string out;
    for (const std::string& name : list) out += (out.empty() ? "" : ", ") + name;
    return out;
  }

 private:
  std::vector<std::wstring> entries() const {
    std::vector<std::wstring> list;
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW((path_ + L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return list;
    do {
      const std::wstring name = fd.cFileName;
      if (name != L"." && name != L"..") list.push_back(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return list;
  }

  std::wstring path_;
};

// Closes a handle the test opened, also when a check fails.
struct OpenHandle {
  HANDLE h;
  ~OpenHandle() {
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
  }
};

// Writes `data` to `path` exactly (CREATE_ALWAYS); fails the test on error.
void writeRaw(const std::wstring& path, const std::string& data) {
  OpenHandle f{CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)};
  if (f.h == INVALID_HANDLE_VALUE) FAIL("cannot create " + str::narrow(path));
  DWORD written = 0;
  if (!data.empty() && !WriteFile(f.h, data.data(), static_cast<DWORD>(data.size()), &written, nullptr))
    FAIL("cannot write " + str::narrow(path));
  if (written != data.size()) FAIL("short write to " + str::narrow(path));
}

// Whole file contents, or "<missing>" when the file cannot be opened.
std::string readRaw(const std::wstring& path) {
  OpenHandle f{CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
  if (f.h == INVALID_HANDLE_VALUE) return "<missing>";
  std::string data;
  std::vector<char> buf(1 << 16);
  DWORD got = 0;
  while (ReadFile(f.h, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr) && got > 0)
    data.append(buf.data(), got);
  return data;
}

// The error code, or "ok" without an error. When it differs from `expected` the message
// is appended, so the failing check shows it.
std::string codeOf(const std::optional<FileError>& e, const std::string& expected) {
  const std::string code = e ? e->code : "ok";
  return !e || code == expected ? code : code + "（" + e->message + "）";
}
std::string messageOf(const std::optional<FileError>& e) { return e ? e->message : "<ok>"; }
std::string fieldPathOf(const std::optional<FileError>& e) { return e ? e->fieldPath : "<ok>"; }

// toJson().dump() of the project loadProjectFile() reads, or "<code>: <message>".
std::string loaded(const std::wstring& path) {
  Project p;
  const auto err = loadProjectFile(path, p);
  return err ? err->code + ": " + err->message : toJson(p).dump();
}

// What saveProjectFile() must write for `p`.
std::string savedText(const Project& p) { return toJson(p).dump(2) + "\n"; }

}  // namespace

#define EXPECT_CODE(e, code) CHECK_EQ(codeOf(e, code), std::string(code))
#define EXPECT_OK(e) EXPECT_CODE(e, "ok")

EDT_TEST(file_load_with_and_without_bom) {
  TempDir dir;
  const std::string text = full().dump(2) + "\n";
  writeRaw(dir.file(L"plain.json"), text);
  writeRaw(dir.file(L"bom.json"), "\xEF\xBB\xBF" + text);
  writeRaw(dir.file(L"最小.json"), kMinimalDoc);
  CHECK_EQ(loaded(dir.file(L"plain.json")), full().dump());
  CHECK_EQ(loaded(dir.file(L"bom.json")), full().dump());
  CHECK_EQ(loaded(dir.file(L"最小.json")), J(kMinimalDoc).dump());
  // CRLF line ends and a compact layout load the same model.
  std::string crlf;
  for (char c : text) crlf += c == '\n' ? std::string("\r\n") : std::string(1, c);
  writeRaw(dir.file(L"crlf.json"), crlf);
  CHECK_EQ(loaded(dir.file(L"crlf.json")), full().dump());
  writeRaw(dir.file(L"compact.json"), full().dump());
  CHECK_EQ(loaded(dir.file(L"compact.json")), full().dump());
  // Loading neither changes the file nor leaves anything behind.
  CHECK(readRaw(dir.file(L"bom.json")) == "\xEF\xBB\xBF" + text);
  CHECK_EQ(dir.names(), std::string("bom.json, compact.json, crlf.json, plain.json, 最小.json"));
}

EDT_TEST(file_load_io_and_size_errors) {
  TempDir dir;
  Project p;
  const auto missing = loadProjectFile(dir.file(L"missing.json"), p);
  EXPECT_CODE(missing, "io_error");
  CHECK(contains(messageOf(missing), "无法打开工程文件："));
  CHECK(messageOf(missing).size() > std::string("无法打开工程文件：").size());  // the system text follows
  EXPECT_CODE(loadProjectFile(dir.file(L"no-dir\\p.json"), p), "io_error");
  EXPECT_CODE(loadProjectFile(L"", p), "io_error");
  CHECK(CreateDirectoryW(dir.file(L"sub").c_str(), nullptr));
  EXPECT_CODE(loadProjectFile(dir.file(L"sub"), p), "io_error");
  const auto device = loadProjectFile(L"\\\\.\\NUL", p);
  EXPECT_CODE(device, "io_error");
  CHECK_EQ(messageOf(device), std::string("所选路径不是普通文件"));

  // The limit counts the whole file, BOM included: exactly kMaxProjectFileBytes loads.
  const std::string text = full().dump(2);
  const std::string padded = text + std::string(kMaxProjectFileBytes - text.size(), ' ');
  writeRaw(dir.file(L"max.json"), padded);
  CHECK_EQ(loaded(dir.file(L"max.json")), full().dump());
  writeRaw(dir.file(L"over.json"), padded + " ");
  const auto over = loadProjectFile(dir.file(L"over.json"), p);
  EXPECT_CODE(over, "too_large");
  CHECK_EQ(messageOf(over), std::string("工程文件为 8388609 字节，超过 8 MiB（8388608 字节）上限"));
  writeRaw(dir.file(L"bom-over.json"),
           "\xEF\xBB\xBF" + text + std::string(kMaxProjectFileBytes - text.size() - 2, ' '));
  EXPECT_CODE(loadProjectFile(dir.file(L"bom-over.json"), p), "too_large");
  CHECK_EQ(dir.names(), std::string("bom-over.json, max.json, over.json, sub"));
}

EDT_TEST(file_load_invalid_json) {
  TempDir dir;
  const std::wstring f = dir.file(L"p.json");
  // "<code>: <message>" for a file with these contents, or "ok".
  const auto load = [&](const std::string& content) {
    writeRaw(f, content);
    Project p;
    const auto err = loadProjectFile(f, p);
    return err ? err->code + ": " + err->message : std::string("ok");
  };
  const std::string syntax = "invalid_json: 工程文件不是有效的 UTF-8 JSON：";
  // The offset is 1-based and counted from the start of the file, BOM included.
  CHECK_EQ(load("{\"a\":1,}"), syntax + "第 8 字节（第 1 行）附近出错");
  CHECK_EQ(load("\xEF\xBB\xBF{\"a\":1,}"), syntax + "第 11 字节（第 1 行）附近出错");
  CHECK_EQ(load("{\n  \"a\": 1,\n}"), syntax + "第 13 字节（第 3 行）附近出错");
  CHECK_EQ(load("{\r\n  \"a\": 1,\r\n}"), syntax + "第 15 字节（第 3 行）附近出错");
  CHECK_EQ(load(""), syntax + "第 1 字节（第 1 行）附近出错");
  // Strict parsing: no comments, no trailing data, no single quotes, valid UTF-8 only.
  const char* const bad[] = {"   ",
                             "\xEF\xBB\xBF",
                             "\xEF\xBB\xBF\xEF\xBB\xBF{}",
                             "{} x",
                             "{}{}",
                             "{\"a\": 1} // c",
                             "/* c */ {}",
                             "{'a': 1}",
                             "{\"a\": 01}",
                             "{\"a\": NaN}",
                             "[1,]",
                             "{\"a\": \"tab\there\"}",
                             "{\"a\": \"\xFF\"}",
                             "{\"a\": \"\xC0\xAF\"}",
                             "{\"a\": \"\xED\xA0\x80\"}"};
  for (const char* content : bad)
    CHECK_EQ(std::string(content) + " -> " + load(content).substr(0, syntax.size()),
             std::string(content) + " -> " + syntax);
  // Numbers beyond the double range.
  const std::string range = "invalid_json: 工程文件不是有效的 JSON：包含超出范围的数值";
  CHECK_EQ(load("[1e999]"), range);
  CHECK_EQ(load("{\"schemaVersion\": -1e400}"), range);
  // UTF-16 files get their own hint.
  CHECK_EQ(load(std::string("\xFF\xFE{\0}\0", 6)), std::string("invalid_json: 工程文件是 UTF-16 编码，请另存为 UTF-8"));
  CHECK(contains(load(std::string("\xFE\xFF\0{\0}", 6)), "UTF-16"));
  CHECK_EQ(dir.names(), std::string("p.json"));
}

EDT_TEST(file_load_invalid_project) {
  TempDir dir;
  const std::wstring f = dir.file(L"p.json");
  // "<code> <fieldPath> | <message>" for a file holding `doc`, or "ok".
  const auto load = [&](const Json& doc) {
    writeRaw(f, doc.dump(2));
    Project p;
    const auto err = loadProjectFile(f, p);
    return err ? err->code + " " + err->fieldPath + " | " + err->message : std::string("ok");
  };
  const Json stopBits = with(full(), "/channels/0/settings/stopBits", 3);
  CHECK_EQ(load(stopBits), "invalid_project channels[0].settings.stopBits | 工程内容不合法：channels[0].settings.stopBits：" +
                               errorMessage(stopBits));
  const Json version = with(full(), "/schemaVersion", 2);
  CHECK_EQ(load(version), "invalid_project schemaVersion | 工程内容不合法：schemaVersion：" + errorMessage(version));
  const Json selection = with(full(), "/uiState/selectedChannelId", "ch-gone");
  CHECK_EQ(load(selection), std::string("invalid_project uiState.selectedChannelId | "
                                        "工程内容不合法：uiState.selectedChannelId：通道 “ch-gone” 不存在"));
  CHECK_EQ(load(J("{}")), "invalid_project schemaVersion | 工程内容不合法：schemaVersion：" + errorMessage(J("{}")));
  // A document that is not an object has the empty path and no path prefix.
  CHECK_EQ(load(J("[]")), "invalid_project  | 工程内容不合法：" + errorMessage(J("[]")));
  CHECK_EQ(load(full()), std::string("ok"));
}

EDT_TEST(file_save_new_and_overwrite) {
  TempDir dir;
  const std::wstring f = dir.file(L"台架 工程.json");
  Project p;
  CHECK(!parseProject(full(), p));
  EXPECT_OK(saveProjectFile(f, p));
  CHECK_EQ(readRaw(f), savedText(p));
  CHECK_EQ(loaded(f), full().dump());
  CHECK_EQ(dir.names(), std::string("台架 工程.json"));

  // Overwrite with a smaller model: the new contents replace the old ones completely.
  Project q = p;
  q.projectName = "改名后";
  q.presets.clear();
  removeChannel(q, "ch-old");
  CHECK(savedText(q).size() < savedText(p).size());
  EXPECT_OK(saveProjectFile(f, q));
  CHECK_EQ(readRaw(f), savedText(q));
  CHECK_EQ(loaded(f), toJson(q).dump());
  // And back to the larger one.
  EXPECT_OK(saveProjectFile(f, p));
  CHECK_EQ(readRaw(f), savedText(p));
  // A target that is not a project file is replaced as well.
  writeRaw(f, "not json");
  EXPECT_OK(saveProjectFile(f, q));
  CHECK_EQ(loaded(f), toJson(q).dump());

  // The minimal project is saved exactly as ARCHITECTURE.md shows it.
  Project minimal;
  CHECK(!parseProject(J(kMinimalDoc), minimal));
  EXPECT_OK(saveProjectFile(dir.file(L"min.json"), minimal));
  CHECK_EQ(readRaw(dir.file(L"min.json")), std::string(kMinimalDoc) + "\n");
  // No temporary or backup files are left behind.
  CHECK_EQ(dir.names(), std::string("min.json, 台架 工程.json"));
}

EDT_TEST(atomic_write_exact_bytes) {
  TempDir dir;
  const std::string binary("a\0b\xFF\r\n\x80", 7);
  EXPECT_OK(atomicWriteFile(dir.file(L"bin.dat"), binary));
  CHECK_EQ(readRaw(dir.file(L"bin.dat")), binary);
  EXPECT_OK(atomicWriteFile(dir.file(L"empty.dat"), ""));
  CHECK_EQ(readRaw(dir.file(L"empty.dat")), std::string());
  // More than one write chunk.
  std::string big;
  for (size_t i = 0; i < 3 * 1024 * 1024 + 7; ++i) big += static_cast<char>(i * 7 % 251);
  EXPECT_OK(atomicWriteFile(dir.file(L"big.dat"), big));
  CHECK(readRaw(dir.file(L"big.dat")) == big);
  // Replacing a large file with a small one leaves no stale tail.
  EXPECT_OK(atomicWriteFile(dir.file(L"big.dat"), binary));
  CHECK_EQ(readRaw(dir.file(L"big.dat")), binary);
  EXPECT_OK(atomicWriteFile(dir.file(L"empty.dat"), big));
  CHECK(readRaw(dir.file(L"empty.dat")) == big);
  EXPECT_OK(atomicWriteFile(dir.file(L"empty.dat"), ""));
  CHECK_EQ(readRaw(dir.file(L"empty.dat")), std::string());
  // Forward slashes work as separators.
  std::wstring slashed = dir.file(L"slash.dat");
  std::replace(slashed.begin(), slashed.end(), L'\\', L'/');
  EXPECT_OK(atomicWriteFile(slashed, "x"));
  CHECK_EQ(readRaw(dir.file(L"slash.dat")), std::string("x"));

  // Paths that do not name a writable file.
  EXPECT_CODE(atomicWriteFile(L"", "x"), "io_error");
  CHECK(CreateDirectoryW(dir.file(L"sub").c_str(), nullptr));
  const auto onDir = atomicWriteFile(dir.file(L"sub"), "x");
  EXPECT_CODE(onDir, "io_error");
  CHECK_EQ(messageOf(onDir), std::string("保存目标是文件夹，不是文件"));
  EXPECT_CODE(atomicWriteFile(dir.file(L"sub\\"), "x"), "io_error");
  EXPECT_CODE(atomicWriteFile(dir.path(), "x"), "io_error");
  EXPECT_CODE(atomicWriteFile(dir.file(L"missing\\x.dat"), "x"), "io_error");
  EXPECT_CODE(atomicWriteFile(dir.file(L"bad?name.dat"), "x"), "io_error");
  CHECK_EQ(dir.names(), std::string("big.dat, bin.dat, empty.dat, slash.dat, sub"));
}

EDT_TEST(file_save_failures_keep_old_file) {
  TempDir dir;
  Project p;
  CHECK(!parseProject(full(), p));
  const std::string old = "旧内容\r\n";

  // The directory does not exist, or the path names no file: nothing is created.
  EXPECT_CODE(saveProjectFile(dir.file(L"missing\\p.json"), p), "io_error");
  EXPECT_CODE(saveProjectFile(dir.path(), p), "io_error");
  CHECK_EQ(dir.names(), std::string(""));

  // A read-only target is refused and left as it was.
  const std::wstring readOnly = dir.file(L"readonly.json");
  writeRaw(readOnly, old);
  CHECK(SetFileAttributesW(readOnly.c_str(), FILE_ATTRIBUTE_READONLY));
  const auto roErr = saveProjectFile(readOnly, p);
  EXPECT_CODE(roErr, "io_error");
  CHECK_EQ(messageOf(roErr), std::string("目标文件是只读的，不能覆盖"));
  CHECK_EQ(readRaw(readOnly), old);

  // A target another program holds open without sharing write or delete access: the
  // replace fails, the old file keeps its name and contents, and nothing is left over.
  const std::wstring held = dir.file(L"held.json");
  writeRaw(held, old);
  {
    OpenHandle h{CreateFileW(held.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL, nullptr)};
    CHECK(h.h != INVALID_HANDLE_VALUE);
    const auto heldErr = saveProjectFile(held, p);
    EXPECT_CODE(heldErr, "io_error");
    const std::string keep = "无法替换原工程文件，原文件保持不变：";
    CHECK_EQ(messageOf(heldErr).substr(0, keep.size()), keep);
    CHECK_EQ(readRaw(held), old);
    CHECK_EQ(dir.names(), std::string("held.json, readonly.json"));
  }
  // Once it is closed the same save succeeds.
  EXPECT_OK(saveProjectFile(held, p));
  CHECK_EQ(readRaw(held), savedText(p));

  // Models that would not load again are refused before anything is written, both over
  // an existing file and at a new path.
  const std::wstring target = dir.file(L"target.json");
  writeRaw(target, old);
  Project badHex = p;
  badHex.presets[0].encoding = PresetEncoding::Hex;
  badHex.presets[0].data = "zz";
  Project dangling = p;
  dangling.parsers[0].channelId = "ch-gone";
  Project huge = p;  // valid, but its file would exceed kMaxProjectFileBytes
  for (int i = 0; i < 9; ++i) {
    Preset big;
    big.id = "big-" + std::to_string(i);
    big.encoding = PresetEncoding::Text;
    big.data = std::string(kMaxPresetBytes, 'a');
    huge.presets.push_back(big);
  }
  CHECK(!validate(huge));
  for (const std::wstring& path : {target, dir.file(L"new.json")}) {
    const auto hexErr = saveProjectFile(path, badHex);
    EXPECT_CODE(hexErr, "invalid_project");
    CHECK_EQ(fieldPathOf(hexErr), std::string("presets[0].data"));
    const std::string refused = "工程内容不合法，未保存：presets[0].data：";
    CHECK_EQ(messageOf(hexErr).substr(0, refused.size()), refused);
    const auto refErr = saveProjectFile(path, dangling);
    EXPECT_CODE(refErr, "invalid_project");
    CHECK_EQ(fieldPathOf(refErr), std::string("parsers[0].channelId"));
    const auto sizeErr = saveProjectFile(path, huge);
    EXPECT_CODE(sizeErr, "too_large");
    CHECK(contains(messageOf(sizeErr), "保存后将无法再加载，未保存"));
  }
  CHECK_EQ(readRaw(target), old);
  CHECK_EQ(dir.names(), std::string("held.json, readonly.json, target.json"));

  // A valid model then saves normally over the old file.
  EXPECT_OK(saveProjectFile(target, p));
  CHECK_EQ(loaded(target), full().dump());
  CHECK_EQ(dir.names(), std::string("held.json, readonly.json, target.json"));
}

EDT_TEST(multisend_roundtrip_validation_and_v1_compatibility) {
  // 1. Legacy v1 documents without multiSend remain 100% byte-identical on round-trip.
  Project minimal;
  CHECK(!parseProject(J(kMinimalDoc), minimal));
  CHECK(minimal.multiSend.empty());
  CHECK(!toJson(minimal).contains("multiSend"));
  CHECK_EQ(toJson(minimal).dump(2), std::string(kMinimalDoc));

  Project legacyFull;
  CHECK(!parseProject(full(), legacyFull));
  CHECK(legacyFull.multiSend.empty());
  CHECK(!toJson(legacyFull).contains("multiSend"));
  CHECK_EQ(toJson(legacyFull).dump(), full().dump());

  // 2. Valid multiSend via applySettingsUpdate, parseProject, and atomic file save/load.
  const Json msPatch = J(R"({
    "expectedRevision": "1",
    "multiSend": {
      "hexMode": true,
      "appendNewline": true,
      "appendChecksum": true,
      "numpadShortcut": false,
      "periodMs": 250,
      "activePage": 1,
      "pages": [
        [
          {"enabled": true, "name": "查状态", "data": "AA 55 C9 01 01"},
          {"enabled": false, "name": "切模式", "data": "AA 55 C5 01 01"}
        ],
        [
          {"enabled": true, "name": "写参数", "data": "AA 55 C3 04 63 84 00 00"}
        ]
      ]
    }
  })");
  Project p = legacyFull;
  CHECK(!applySettingsUpdate(msPatch, p));
  CHECK(!p.multiSend.empty());
  CHECK_EQ(p.multiSend.periodMs, uint32_t{250});
  CHECK_EQ(p.multiSend.activePage, uint32_t{1});
  CHECK_EQ(p.multiSend.pages.size(), size_t{2});
  CHECK_EQ(p.multiSend.pages[0].size(), size_t{2});
  CHECK_EQ(p.multiSend.pages[0][0].name, std::string("查状态"));
  CHECK_EQ(p.multiSend.pages[0][0].data, std::string("AA 55 C9 01 01"));

  const Json serialized = toJson(p);
  CHECK(serialized.contains("multiSend"));
  Project reparsed;
  CHECK(!parseProject(serialized, reparsed));
  CHECK_EQ(toJson(reparsed).dump(), serialized.dump());

  TempDir dir;
  const std::wstring msFile = dir.file(L"multisend.json");
  EXPECT_OK(saveProjectFile(msFile, p));
  CHECK_EQ(loaded(msFile), serialized.dump());

  // Clearing multiSend (null or empty pages) omits "multiSend" again for clean compatibility.
  CHECK(!applySettingsUpdate(J(R"({"multiSend": null})"), p));
  CHECK(p.multiSend.empty());
  CHECK(!toJson(p).contains("multiSend"));
  CHECK_EQ(toJson(p).dump(), full().dump());

  // 3. Boundary and invalid field checks.
  const auto badPath = [&](const Json& patch) {
    Project copy = legacyFull;
    const auto err = applySettingsUpdate(patch, copy);
    return err ? err->path : std::string("<valid>");
  };
  CHECK_EQ(badPath(J(R"({"multiSend": []})")), std::string("multiSend"));
  CHECK_EQ(badPath(J(R"({"multiSend": {"unknownKey": 1}})")), std::string("multiSend.unknownKey"));
  CHECK_EQ(badPath(J(R"({"multiSend": {"periodMs": 9}})")), std::string("multiSend.periodMs"));
  CHECK_EQ(badPath(J(R"({"multiSend": {"periodMs": 3600001}})")), std::string("multiSend.periodMs"));
  CHECK_EQ(badPath(J(R"({"multiSend": {"hexMode": "yes"}})")), std::string("multiSend.hexMode"));
  CHECK_EQ(badPath(J(R"({"multiSend": {"pages": [[]]}})")), std::string("multiSend.pages[0]"));
  CHECK_EQ(badPath(J(R"({"multiSend": {"activePage": 1, "pages": [[{"data": "AA"}]]}})")),
           std::string("multiSend.activePage"));

  Json elevenSlots = Json::array();
  for (int i = 0; i < 11; ++i) elevenSlots.push_back(Json{{"data", "01"}});
  CHECK_EQ(badPath(Json{{"multiSend", {{"pages", Json::array({elevenSlots})}}}}),
           std::string("multiSend.pages[0]"));

  Json twentyOnePages = Json::array();
  for (int i = 0; i < 21; ++i) twentyOnePages.push_back(Json::array({Json{{"data", "01"}}}));
  CHECK_EQ(badPath(Json{{"multiSend", {{"pages", twentyOnePages}}}}),
           std::string("multiSend.pages"));

  CHECK_EQ(badPath(Json{{"multiSend", {{"pages", Json::array({Json::array({Json{{"name", std::string(101, 'a')}}})})}}}}),
           std::string("multiSend.pages[0][0].name"));
  CHECK_EQ(badPath(Json{{"multiSend", {{"pages", Json::array({Json::array({Json{{"data", std::string(65537, 'A')}}})})}}}}),
           std::string("multiSend.pages[0][0].data"));
}

EDT_TEST(multisend_strict_types_unicode_bounds_and_empty_model_save) {
  Project base;
  CHECK(!parseProject(J(kMinimalDoc), base));
  const auto bad = [&](const Json& config) {
    Project copy = base;
    const auto err = applySettingsUpdate(Json{{"multiSend", config}}, copy);
    CHECK_EQ(toJson(copy).dump(), toJson(base).dump());
    return err ? err->path : std::string("<valid>");
  };
  for (const char* key : {"hexMode", "appendNewline", "appendChecksum", "numpadShortcut", "periodMs", "activePage", "pages"})
    CHECK_EQ(bad(Json{{key, nullptr}}), std::string("multiSend.") + key);
  for (const char* key : {"enabled", "name", "data"})
    CHECK_EQ(bad(Json{{"pages", Json::array({Json::array({Json{{key, nullptr}}})})}}), std::string("multiSend.pages[0][0].") + key);
  CHECK_EQ(bad(J(R"({"pages":[[{"extra":true}]]})")), std::string("multiSend.pages[0][0].extra"));
  for (const char* value : {"1000.0", "\"1000\"", "true", "18446744073709551615"})
    CHECK_EQ(bad(J((std::string("{\"periodMs\":") + value + "}").c_str())), std::string("multiSend.periodMs"));
  CHECK_EQ(bad(J(R"({"activePage":19})")), std::string("multiSend.activePage"));
  CHECK_EQ(bad(J(R"({"activePage":1,"pages":[]})")), std::string("multiSend.activePage"));
  CHECK_EQ(bad(J(R"({"hexMode":false,"pages":[]})")), std::string("multiSend.hexMode"));
  CHECK_EQ(bad(J(R"({"periodMs":500,"pages":[]})")), std::string("multiSend.periodMs"));
  CHECK(!applySettingsUpdate(J(R"({"multiSend":{"pages":[]}})"), base));
  CHECK(base.multiSend.empty());

  const auto config = [](const std::string& name, const std::string& data) {
    return Json{{"pages", Json::array({Json::array({Json{{"enabled", true}, {"name", name}, {"data", data}}})})}};
  };
  std::string astral;
  for (int i = 0; i < 100; ++i) astral += "😀";
  Project good = base;
  CHECK(!applySettingsUpdate(Json{{"multiSend", config(astral, std::string(65536, 'A'))}}, good));
  CHECK_EQ(bad(config(astral + "😀", "")), std::string("multiSend.pages[0][0].name"));
  std::string chinese;
  for (int i = 0; i < 21845; ++i) chinese += "中"; // 65535 UTF-8 bytes
  CHECK(!applySettingsUpdate(Json{{"multiSend", config("", chinese + "A")}}, good));
  CHECK_EQ(bad(config("", chinese + "AA")), std::string("multiSend.pages[0][0].data"));
  CHECK_EQ(bad(config(std::string("\xC0\xAF", 2), "")), std::string("multiSend.pages[0][0].name"));
  CHECK_EQ(bad(config("", std::string("\xED\xA0\x80", 3))), std::string("multiSend.pages[0][0].data"));

  TempDir dir;
  const auto path = dir.file(L"held.json"), fresh = dir.file(L"fresh.json");
  EXPECT_OK(saveProjectFile(path, base));
  const std::string original = readRaw(path);
  for (int mode = 0; mode < 4; ++mode) {
    Project invalid = base;
    if (mode == 0) invalid.multiSend.hexMode = false;
    if (mode == 1) invalid.multiSend.periodMs = 9;
    if (mode == 2) invalid.multiSend.activePage = 1;
    if (mode == 3) invalid.multiSend.pages = {std::vector<MultiSendItem>(11)};
    CHECK(validate(invalid));
    EXPECT_CODE(saveProjectFile(path, invalid), "invalid_project");
    EXPECT_CODE(saveProjectFile(fresh, invalid), "invalid_project");
    CHECK_EQ(readRaw(path), original);
    CHECK_EQ(dir.names(), std::string("held.json"));
  }
}

EDT_TEST(canfd_channel_validation_and_roundtrip) {
  const Json canBody = J(R"json({
    "displayName": "ZQWL CANFD 测试",
    "type": "canFd",
    "settings": {
      "driverMode": "native",
      "portName": "COM9",
      "deviceType": 41,
      "deviceIndex": 0,
      "channelCount": 2,
      "saveToFlash": false,
      "channels": [
        {
          "enabled": true,
          "protocol": "canfd",
          "canfdStandard": "iso",
          "workMode": "normal",
          "arbBaud": 1000000,
          "dataBaud": 5000000,
          "customBaud": true,
          "arbTiming": {"brp": 3, "tseg1": 14, "tseg2": 5, "sjw": 1},
          "dataTiming": {"brp": 1, "tseg1": 8, "tseg2": 3, "sjw": 1},
          "customBaudString": "1Mbps(75%),5Mbps(75%),(60,03800E05,01800803)",
          "resistanceEnabled": true,
          "filterEnabled": true,
          "filters": [
            {"enabled": true, "extended": false, "acceptId": 256, "mask": 2032}
          ]
        },
        {
          "enabled": false,
          "protocol": "can",
          "canfdStandard": "iso",
          "workMode": "normal",
          "arbBaud": 500000,
          "dataBaud": 2000000,
          "customBaud": false,
          "resistanceEnabled": false,
          "filterEnabled": false,
          "filters": []
        }
      ],
      "groupSend": {
        "periodMs": 200,
        "repeatCount": -1,
        "txMode": 0,
        "items": [
          {
            "enabled": true,
            "channelIndex": 0,
            "id": 256,
            "extended": false,
            "remote": false,
            "canfd": true,
            "brs": true,
            "dlc": 12,
            "dataHex": "11 22 33 44",
            "delayMs": 50
          }
        ]
      }
    }
  })json");
  Channel ch;
  CHECK(!parseChannelDefinition(canBody, ch));
  CHECK_EQ(ch.type(), ChannelType::CanFd);
  ch.id = "ch-canfd01";
  Project p;
  CHECK(!parseProject(J(kMinimalDoc), p));
  p.channels.push_back(ch);
  Project roundtrip;
  CHECK(!parseProject(toJson(p), roundtrip));
  CHECK_EQ(toJson(roundtrip).dump(), toJson(p).dump());

  const auto errPath = [&](const Json& body) {
    Channel out;
    const auto e = parseChannelDefinition(body, out);
    return e ? e->path : std::string("<valid>");
  };
  CHECK_EQ(errPath(without(canBody, "/settings/portName")), "settings.portName");
  CHECK_EQ(errPath(with(canBody, "/settings/channels/0/canfdStandard", "nonIso")),
           "settings.channels[0].canfdStandard");
  CHECK_EQ(errPath(with(canBody, "/settings/channels/0/workMode", "listenOnly")),
           "settings.channels[0].workMode");
  // zlgcan mode allows nonIso and listenOnly without a COM port
  Json zlgBody = without(canBody, "/settings/portName");
  zlgBody["settings"]["driverMode"] = "zlgcan";
  zlgBody["settings"]["channels"][0]["canfdStandard"] = "nonIso";
  zlgBody["settings"]["channels"][0]["workMode"] = "listenOnly";
  CHECK(!parseChannelDefinition(zlgBody, ch));
  // CANFD groupSend remote frame rejected
  CHECK_EQ(errPath(with(canBody, "/settings/groupSend/items/0/remote", true)),
           "settings.groupSend.items[0].remote");
}

EDT_TEST_MAIN()
