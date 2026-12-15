#pragma once
// ZQWL USBCANFD USB-CDC binary protocol (V1.05), 60 MHz bit-timing calculator,
// ZLG custom baudrate string helpers, streaming packet parser, and ISO 11898
// bus-load estimator. Pure C++17: no Win32, no I/O.

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace edt::zqwl {

constexpr uint16_t kZqwlVendorId = 0x3562;
constexpr uint32_t kZqwlClockHz = 60'000'000;
constexpr size_t kConfigFrameBytes = 22;
constexpr size_t kDevStructBytes = 552;
constexpr size_t kDevPagePayloadBytes = 512;
constexpr size_t kDevConfigReadReqBytes = 11;
constexpr size_t kDevConfigAckBytes = 11;
constexpr size_t kDevConfigFrameBytes = 533;
constexpr size_t kUsbCdcPacketBytes = 64;
constexpr size_t kHeartbeat12Bytes = 17;
constexpr size_t kHeartbeat12V11Bytes = 18;
constexpr size_t kHeartbeat4Bytes = 32;
constexpr size_t kHeartbeat4V11Bytes = 33;
constexpr size_t kMaxFiltersPerChannel = 14;
constexpr size_t kMaxCanFdPayload = 64;

constexpr uint8_t kDevCanTypeFdBit = 0x80;
constexpr uint8_t kDevCanNonIsoBit = 0x10;
constexpr uint8_t kDevCanFilterEnBit = 0x08;

constexpr uint32_t kDevFilterEnableBit = 0x80000000u;
constexpr uint32_t kDevFilterExtendedBit = 0x40000000u;
constexpr uint32_t kDevFilterMaskBits = 0x1FFFFFFFu;

struct DeviceModelSpec {
  uint16_t pid;
  const char* code;
  const char* displayName;
  uint8_t channelCount;
  bool supportsCanFd;
  uint32_t zlgDeviceType;
};

const std::array<DeviceModelSpec, 6>& deviceModels();
const DeviceModelSpec* findModelByPid(uint16_t pid);
const DeviceModelSpec* findModelByZlgType(uint32_t zlgDeviceType);
bool parseVidPidFromHardwareId(std::string_view hwId, uint16_t& vid, uint16_t& pid);

// Preset baudrate tables (V1.05 pages 6-7).
std::optional<uint8_t> arbBaudToCode(uint32_t baud);
std::optional<uint32_t> arbCodeToBaud(uint8_t code);
std::optional<uint8_t> dataBaudToCode(uint32_t baud);
std::optional<uint32_t> dataCodeToBaud(uint8_t code);
const std::array<uint32_t, 15>& presetArbBauds();
const std::array<uint32_t, 11>& presetDataBauds();

// DLC validation & normalization.
bool isValidCanDlc(uint8_t dlc);
bool isValidCanFdDlc(uint8_t dlc);
uint8_t normalizeCanFdDlc(size_t len);

// 60 MHz bit timing (physical 1-based fields: brp 1..1024, tseg1 1..16, tseg2 1..8, sjw 1..4).
struct BitTiming {
  uint16_t brp = 3;
  uint8_t tseg1 = 14;
  uint8_t tseg2 = 5;
  uint8_t sjw = 1;
};

struct BitTimingCandidate {
  BitTiming timing;
  double actualBaud = 0.0;
  double samplePointPct = 0.0;
  double diffPct = 0.0;
  uint32_t zlgValue = 0;
  std::string zlgValueHex;
};

bool isValidBitTiming(const BitTiming& t);
double actualBaud(const BitTiming& t);
double samplePointPct(const BitTiming& t);
uint32_t encodeZlgTimingWord(const BitTiming& t);
bool decodeZlgTimingWord(uint32_t word, BitTiming& out);

std::vector<BitTimingCandidate> calculateBitTimings(uint32_t targetBaud, uint8_t sjw = 1,
                                                    bool requireTseg2GeSjw = true,
                                                    double maxDiffPct = 0.5,
                                                    size_t maxResults = 64);

std::string formatZlgCustomBaudString(const BitTiming& arb, const BitTiming& data);
bool parseZlgCustomBaudString(std::string_view s, BitTiming& arb, BitTiming& data);

enum class FrameFormat : uint8_t { Standard = 0, Extended = 1 };
enum class FrameType : uint8_t { Data = 0, Remote = 1 };
enum class Protocol : uint8_t { Can = 0, CanFd = 1 };
enum class TransmitMode : uint8_t {
  Normal = 0,
  SingleShot = 1,
  SelfTest = 2,
  SingleSelfTest = 3,
};
enum class BusState : uint8_t { Normal = 0, Warning = 1, Passive = 2, BusOff = 3 };

struct CanFrame {
  uint8_t channel = 0;  // 0..7
  uint32_t id = 0;
  FrameFormat format = FrameFormat::Standard;
  FrameType type = FrameType::Data;
  Protocol protocol = Protocol::Can;
  bool brs = false;
  bool esi = false;
  TransmitMode txMode = TransmitMode::Normal;
  uint8_t dlc = 0;
  std::array<uint8_t, kMaxCanFdPayload> data{};
};

struct ChannelParamCmd {
  uint8_t channel = 0;  // 0..3
  bool customBaud = false;
  uint32_t arbBaud = 500000;
  uint32_t dataBaud = 2000000;
  BitTiming arbTiming{};
  BitTiming dataTiming{};
  bool filterMasterEnable = false;
};

struct FilterCmd {
  uint8_t channel = 0;  // 0..3
  uint8_t group = 0;    // 0..13
  bool enabled = false;
  bool extended = false;
  uint32_t acceptId = 0;
  uint32_t mask = 0;
};

struct SystemControlCmd {
  bool saveToFlash = false;
  bool reset = false;
  std::array<bool, 4> channelEnable{};
};

struct DeviceInfoReply {
  std::string model;
  std::string firmwareVersion;
};

struct ConfigPacket {
  uint8_t cmd = 0;
  uint8_t rw = 0;
  std::array<uint8_t, 16> payload{};
};

struct ChannelHeartbeat {
  bool open = false;
  BusState busState = BusState::Normal;
  uint16_t txRateFps = 0;
  uint16_t rxRateFps = 0;
  uint8_t txErrorCount = 0;
  uint8_t rxErrorCount = 0;
};

struct Heartbeat {
  uint8_t channelCount = 2;  // 2 for 0xFF, 4 for 0xFE
  uint8_t bufStatus = 0;     // USB TX buffer pressure indicator from firmware
  bool hasOpenFlags = false;
  bool isProtocolV11 = false;
  std::array<ChannelHeartbeat, 4> channels{};
};

// Full 552-byte DEV configuration structure used by ZQWL official tools and zlgcan.dll
// via 11-byte read requests and 533-byte paged read/write packets.
struct DevCanFilterSlot {
  uint32_t enFrameTypeMaskId = 0;  // bit 31: enable, bit 30: extended, [28:0]: mask
  uint32_t id = 0;                 // acceptance ID [28:0]
};

struct DevCanBaud {
  uint8_t selfFlag = 0;   // bit 0: custom timing
  uint8_t arbitData = 0;  // (arbCode << 4) | (dataCode & 0x0F)
  uint8_t arbSjw = 1;
  uint8_t arbTseg1 = 14;
  uint8_t arbTseg2 = 5;
  uint8_t dataSjw = 1;
  uint8_t dataTseg1 = 8;
  uint8_t dataTseg2 = 3;
  uint16_t arbBrp = 3;
  uint16_t dataBrp = 1;
};

struct DevCanConfig {
  uint8_t canTypeFilter = kDevCanTypeFdBit;  // bit 7: CANFD, bit 4: Non-ISO, bit 3: FilterEn
  uint8_t enableFlag = 0;                    // 0 = stopped, 1 = started
  uint8_t resv2 = 0;
  uint8_t resv3 = 0;
  DevCanBaud baud{};
  std::array<DevCanFilterSlot, kMaxFiltersPerChannel> filters{};
};

struct DevConfig {
  std::array<uint8_t, 4> softVer{};
  std::array<uint8_t, 12> model{};
  std::array<uint8_t, 4> serialDate{};
  std::array<uint32_t, 3> serialCpuId{};
  std::array<uint8_t, 4> bootVer{};
  uint8_t updateFlag = 0;
  uint8_t canRepeaterDir = 0;
  uint8_t useDllFlag = 0;
  uint8_t protocolVer = 0;
  std::array<DevCanConfig, 4> channels{};
};

struct DevConfigPagePacket {
  uint8_t op = 0;  // 0x00 = device read reply, 0x01 = host write
  uint16_t page = 0;
  std::array<uint8_t, kDevPagePayloadBytes> payload{};
  uint16_t crc16 = 0;
  bool crcValid = false;
};

struct DevConfigAckPacket {
  uint8_t op = 0;  // 0x00 = read request, 0x01 = write ack
  std::array<uint8_t, kDevConfigAckBytes> raw{};
};

// Encode 22-byte legacy V1.05 configuration commands (0x49 0x3B <cmd> <rw> <D0..D15> 0x45 0x2E).
std::array<uint8_t, kConfigFrameBytes> encodeReadDeviceInfo();
std::array<uint8_t, kConfigFrameBytes> encodeReadSerialNumber();
std::array<uint8_t, kConfigFrameBytes> encodeReadChannelParam(uint8_t channel);
std::array<uint8_t, kConfigFrameBytes> encodeReadFilter(uint8_t channel, uint8_t group);
bool encodeWriteChannelParam(const ChannelParamCmd& cmd, std::array<uint8_t, kConfigFrameBytes>& out,
                             std::string* error = nullptr);
bool encodeWriteFilter(const FilterCmd& cmd, std::array<uint8_t, kConfigFrameBytes>& out,
                       std::string* error = nullptr);
std::array<uint8_t, kConfigFrameBytes> encodeSystemControl(const SystemControlCmd& cmd);

// Decode 22-byte legacy configuration replies.
bool decodeConfigPacket(const uint8_t* data, size_t len, ConfigPacket& out);
DeviceInfoReply parseDeviceInfoReply(const ConfigPacket& pkt);
std::string parseSerialNumberReply(const ConfigPacket& pkt);

// 533-byte DEV configuration protocol & USB-CDC padding helpers.
uint16_t modbusCrc16(const uint8_t* data, size_t len);
uint16_t devConfigPageCount(uint8_t channelCount);
std::array<uint8_t, kDevStructBytes> serializeDevConfig(const DevConfig& dev);
bool deserializeDevConfig(const uint8_t* data, size_t len, DevConfig& out);
std::string devConfigModelString(const DevConfig& dev);
std::string devConfigSoftVerString(const DevConfig& dev);
std::string devConfigBootVerString(const DevConfig& dev);
std::string devConfigSerialString(const DevConfig& dev);
std::array<uint8_t, kDevConfigReadReqBytes> encodeDevConfigReadReq(uint16_t page);
std::array<uint8_t, kDevConfigFrameBytes> encodeDevConfigWritePage(
    uint16_t page, const std::array<uint8_t, kDevStructBytes>& devBytes);
std::array<uint8_t, kDevConfigFrameBytes> encodeDevConfigReplyPage(
    uint16_t page, const std::array<uint8_t, kDevStructBytes>& devBytes);
void padUsbCdcTxIfNeeded(std::vector<uint8_t>& wire, uint8_t channelCount);

// Encode/decode CAN(FD) frames and heartbeats.
bool encodeCanFrame(const CanFrame& frame, std::vector<uint8_t>& out, std::string* error = nullptr);
bool decodeHeartbeat(const uint8_t* data, size_t len, Heartbeat& out);

struct ParsedPacket {
  enum class Kind { Config, DevConfigPage, DevConfigAck, Heartbeat, CanFrame };
  Kind kind = Kind::CanFrame;
  ConfigPacket config{};
  DevConfigPagePacket devPage{};
  DevConfigAckPacket devAck{};
  Heartbeat heartbeat{};
  CanFrame frame{};
};

// Bounded streaming parser for interleaved 22B config replies, 17B/32B heartbeats,
// and variable-length 0x5A...0xA5 CAN(FD) frames.
class StreamParser {
 public:
  static constexpr size_t kMaxBufferBytes = 65536;

  void feed(const uint8_t* data, size_t len, std::vector<ParsedPacket>& out);
  void reset();
  void setProtocolVersion(uint8_t ver) { protocolVer_ = ver; }
  size_t droppedBytes() const { return droppedBytes_; }
  size_t bufferedBytes() const { return buf_.size(); }

 private:
  std::vector<uint8_t> buf_;
  size_t droppedBytes_ = 0;
  uint8_t protocolVer_ = 0xFF;  // 0xFF = auto, 0 = V1.0, 1 = V1.1
};

// Software ISO 11898 bus-load and FPS estimator over a sliding 1-second window.
class BusLoadEstimator {
 public:
  struct Stats {
    double busLoadPct = 0.0;
    uint16_t txFps = 0;
    uint16_t rxFps = 0;
  };

  static double estimateFrameDurationUs(const CanFrame& f, uint32_t arbBaud, uint32_t dataBaud);

  void record(uint8_t channel, const CanFrame& f, bool isTx, uint32_t arbBaud, uint32_t dataBaud,
              int64_t monoUs);
  Stats query(uint8_t channel, int64_t monoUs);
  void clear(uint8_t channel);
  void clearAll();

 private:
  struct Sample {
    int64_t monoUs = 0;
    double durationUs = 0.0;
    bool isTx = false;
  };
  void prune(uint8_t channel, int64_t monoUs);
  std::array<std::deque<Sample>, 4> samples_{};
};

}  // namespace edt::zqwl
