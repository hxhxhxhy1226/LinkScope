#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "protocol/zqwl_canfd.h"
#include "testing.h"

using namespace edt;
using namespace edt::zqwl;

namespace {

std::vector<uint8_t> hexVec(const char* hex) {
  auto v = bytes::parseHex(hex);
  CHECK(v.has_value());
  return *v;
}

}  // namespace

EDT_TEST(models_and_vid_pid_parsing) {
  CHECK_EQ(deviceModels().size(), size_t{6});
  const auto* m100 = findModelByPid(0x0101);
  CHECK(m100 != nullptr);
  CHECK_EQ(std::string(m100->code), "UCANFD-100");
  CHECK_EQ(m100->channelCount, 1);
  CHECK(m100->supportsCanFd);
  CHECK_EQ(m100->zlgDeviceType, 42u);

  const auto* m400 = findModelByPid(0x0105);
  CHECK(m400 != nullptr);
  CHECK_EQ(m400->channelCount, 4);
  CHECK(m400->supportsCanFd);
  CHECK_EQ(m400->zlgDeviceType, 201u);

  const auto* m101 = findModelByPid(0x0103);
  CHECK(m101 != nullptr);
  CHECK_EQ(m101->channelCount, 1);
  CHECK(!m101->supportsCanFd);
  CHECK_EQ(m101->zlgDeviceType, 3u);

  CHECK(findModelByPid(0x9999) == nullptr);

  uint16_t vid = 0;
  uint16_t pid = 0;
  CHECK(parseVidPidFromHardwareId("USB\\VID_3562&PID_0100&REV_0100", vid, pid));
  CHECK_EQ(vid, 0x3562);
  CHECK_EQ(pid, 0x0100);
  CHECK(parseVidPidFromHardwareId("usb\\vid_3562&pid_0105", vid, pid));
  CHECK_EQ(vid, 0x3562);
  CHECK_EQ(pid, 0x0105);
  CHECK(!parseVidPidFromHardwareId("USB\\VID_1A86&PID_7523", vid, pid) || vid != kZqwlVendorId);
  CHECK(!parseVidPidFromHardwareId("ROOT\\PORTS", vid, pid));
}

EDT_TEST(preset_baudrates_and_dlc_rules) {
  for (size_t i = 0; i < presetArbBauds().size(); ++i) {
    const uint32_t b = presetArbBauds()[i];
    const auto code = arbBaudToCode(b);
    CHECK(code.has_value());
    CHECK_EQ(*code, static_cast<uint8_t>(i));
    CHECK_EQ(*arbCodeToBaud(*code), b);
  }
  CHECK(!arbBaudToCode(123456).has_value());
  CHECK(!arbCodeToBaud(15).has_value());

  for (size_t i = 0; i < presetDataBauds().size(); ++i) {
    const uint32_t b = presetDataBauds()[i];
    const auto code = dataBaudToCode(b);
    CHECK(code.has_value());
    CHECK_EQ(*code, static_cast<uint8_t>(i));
    CHECK_EQ(*dataCodeToBaud(*code), b);
  }
  CHECK(!dataBaudToCode(50000).has_value());
  CHECK(!dataCodeToBaud(11).has_value());

  CHECK(isValidCanDlc(0));
  CHECK(isValidCanDlc(8));
  CHECK(!isValidCanDlc(9));
  for (uint8_t d : {0, 1, 8, 12, 16, 20, 24, 32, 48, 64}) CHECK(isValidCanFdDlc(d));
  for (uint8_t d : {9, 10, 15, 33, 65}) CHECK(!isValidCanFdDlc(d));
  CHECK_EQ(normalizeCanFdDlc(0), 0);
  CHECK_EQ(normalizeCanFdDlc(8), 8);
  CHECK_EQ(normalizeCanFdDlc(9), 12);
  CHECK_EQ(normalizeCanFdDlc(17), 20);
  CHECK_EQ(normalizeCanFdDlc(49), 64);
}

EDT_TEST(baud_calculator_and_zlg_string_match_vendor_manual) {
  // Vendor manual Page 6: 1000kbps -> BRP=3, TSEG1=14, TSEG2=5, SJW=1, SMP=75%, Value=03800E05
  const auto arb = calculateBitTimings(1000000, 1, true, 0.05);
  bool foundArb = false;
  BitTiming arbTarget{};
  for (const auto& c : arb) {
    if (c.timing.brp == 3 && c.timing.tseg1 == 14 && c.timing.tseg2 == 5 && c.timing.sjw == 1) {
      foundArb = true;
      arbTarget = c.timing;
      CHECK(std::fabs(c.samplePointPct - 75.0) < 0.01);
      CHECK(std::fabs(c.actualBaud - 1000000.0) < 0.01);
      CHECK_EQ(c.zlgValueHex, "03800E05");
    }
  }
  CHECK(foundArb);

  // Vendor manual Page 6: 5000kbps -> BRP=1, TSEG1=8, TSEG2=3, SJW=1, SMP=75%, Value=01800803
  const auto data = calculateBitTimings(5000000, 1, true, 0.05);
  bool foundData = false;
  BitTiming dataTarget{};
  for (const auto& c : data) {
    if (c.timing.brp == 1 && c.timing.tseg1 == 8 && c.timing.tseg2 == 3 && c.timing.sjw == 1) {
      foundData = true;
      dataTarget = c.timing;
      CHECK(std::fabs(c.samplePointPct - 75.0) < 0.01);
      CHECK(std::fabs(c.actualBaud - 5000000.0) < 0.01);
      CHECK_EQ(c.zlgValueHex, "01800803");
    }
  }
  CHECK(foundData);

  const std::string zlgStr = formatZlgCustomBaudString(arbTarget, dataTarget);
  CHECK_EQ(zlgStr, "1Mbps(75%),5Mbps(75%),(60,03800E05,01800803)");

  BitTiming parsedArb{}, parsedData{};
  CHECK(parseZlgCustomBaudString(zlgStr, parsedArb, parsedData));
  CHECK_EQ(parsedArb.brp, 3);
  CHECK_EQ(parsedArb.tseg1, 14);
  CHECK_EQ(parsedArb.tseg2, 5);
  CHECK_EQ(parsedArb.sjw, 1);
  CHECK_EQ(parsedData.brp, 1);
  CHECK_EQ(parsedData.tseg1, 8);
  CHECK_EQ(parsedData.tseg2, 3);
  CHECK_EQ(parsedData.sjw, 1);
  CHECK(!parseZlgCustomBaudString("bad,(40,03800E05,01800803)", parsedArb, parsedData));
}

EDT_TEST(config_commands_and_replies_match_v105_manual) {
  const auto cmdInfo = encodeReadDeviceInfo();
  CHECK_EQ(bytes::toHex(cmdInfo.data(), cmdInfo.size()),
           "49 3B 40 52 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 45 2E");

  const auto cmdSn = encodeReadSerialNumber();
  CHECK_EQ(bytes::toHex(cmdSn.data(), cmdSn.size()),
           "49 3B 41 52 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 45 2E");

  // V1.05 Page 9 example: ch0, arb 250kbps (4), data 500kbps (5) -> 0x45
  ChannelParamCmd ch0;
  ch0.channel = 0;
  ch0.customBaud = false;
  ch0.arbBaud = 250000;
  ch0.dataBaud = 500000;
  std::array<uint8_t, kConfigFrameBytes> paramPkt{};
  CHECK(encodeWriteChannelParam(ch0, paramPkt));
  CHECK_EQ(bytes::toHex(paramPkt.data(), paramPkt.size()),
           "49 3B 42 57 00 00 45 00 00 00 00 00 00 00 00 00 00 00 00 00 45 2E");

  // V1.05 Page 6: CAN3 does not support custom baudrate
  ChannelParamCmd ch3Custom;
  ch3Custom.channel = 3;
  ch3Custom.customBaud = true;
  std::string err;
  CHECK(!encodeWriteChannelParam(ch3Custom, paramPkt, &err));

  // V1.05 Page 10 example: saveToFlash=true, enable CAN0
  SystemControlCmd sc;
  sc.saveToFlash = true;
  sc.channelEnable[0] = true;
  const auto sysPkt = encodeSystemControl(sc);
  CHECK_EQ(bytes::toHex(sysPkt.data(), sysPkt.size()),
           "49 3B 44 57 01 00 01 00 00 00 00 00 00 00 00 00 00 00 00 00 45 2E");

  // Filter write: ch1, group 2, enabled, ext, id 0x00030400, mask 0x1FF0FFFF
  FilterCmd fc{1, 2, true, true, 0x00030400u, 0x1FF0FFFFu};
  std::array<uint8_t, kConfigFrameBytes> fltPkt{};
  CHECK(encodeWriteFilter(fc, fltPkt));
  CHECK_EQ(bytes::toHex(fltPkt.data(), fltPkt.size()),
           "49 3B 43 57 01 02 01 01 00 03 04 00 1F F0 FF FF 00 00 00 00 45 2E");

  // Decode Page 8 device info reply: UCANFD-200U + V1.3
  const auto infoReplyRaw =
      hexVec("49 3B 40 52 55 43 41 4E 46 44 2D 32 30 30 55 00 56 31 2E 33 45 2E");
  ConfigPacket cfg{};
  CHECK(decodeConfigPacket(infoReplyRaw.data(), infoReplyRaw.size(), cfg));
  const DeviceInfoReply info = parseDeviceInfoReply(cfg);
  CHECK_EQ(info.model, "UCANFD-200U");
  CHECK_EQ(info.firmwareVersion, "V1.3");

  // Decode Page 9 serial reply: 05 29 56 2E C1 B9 D9 A5
  const auto snReplyRaw =
      hexVec("49 3B 41 52 05 29 56 2E C1 B9 D9 A5 00 00 00 00 00 00 00 00 45 2E");
  CHECK(decodeConfigPacket(snReplyRaw.data(), snReplyRaw.size(), cfg));
  CHECK_EQ(parseSerialNumberReply(cfg), "0529562EC1B9D9A5");
}

EDT_TEST(heartbeat_decoding_17b_and_32b) {
  // V1.05 Page 10 vector: 5A FF ... 20 ... A5 (CAN0 open)
  const auto hb0 = hexVec("5A FF 00 00 00 00 00 00 00 00 20 00 00 00 00 00 A5");
  Heartbeat hb{};
  CHECK(decodeHeartbeat(hb0.data(), hb0.size(), hb));
  CHECK_EQ(hb.channelCount, 2);
  CHECK(hb.channels[0].open);
  CHECK(!hb.channels[1].open);
  CHECK_EQ(hb.channels[0].busState, BusState::Normal);

  // 17B with rates, bus warning/passive, TEC/REC
  const auto hb1 = hexVec("5A FF 03 E8 01 F4 00 0A 00 14 36 00 05 2A 80 87 A5");
  CHECK(decodeHeartbeat(hb1.data(), hb1.size(), hb));
  CHECK(hb.channels[0].open);
  CHECK(hb.channels[1].open);
  CHECK_EQ(hb.channels[0].txRateFps, 1000);
  CHECK_EQ(hb.channels[0].rxRateFps, 500);
  CHECK_EQ(hb.channels[1].txRateFps, 10);
  CHECK_EQ(hb.channels[1].rxRateFps, 20);
  CHECK_EQ(hb.channels[0].busState, BusState::Warning);
  CHECK_EQ(hb.channels[1].busState, BusState::Passive);
  CHECK_EQ(hb.channels[0].txErrorCount, 5);
  CHECK_EQ(hb.channels[0].rxErrorCount, 42);
  CHECK_EQ(hb.channels[1].txErrorCount, 128);
  CHECK_EQ(hb.channels[1].rxErrorCount, 135);

  // 32B 4-channel heartbeat
  std::vector<uint8_t> hb4(32, 0);
  hb4[0] = 0x5A;
  hb4[1] = 0xFE;
  hb4[14] = 0x01;
  hb4[15] = 0x2C;  // ch3 txRate = 300
  hb4[18] = 0x30;  // ch0 open, ch1 open
  hb4[19] = 0x13;  // ch3 open, ch3 BusOff
  hb4[28] = 0x99;  // ch3 txErr
  hb4[29] = 0xAA;  // ch3 rxErr
  hb4[31] = 0xA5;
  CHECK(decodeHeartbeat(hb4.data(), hb4.size(), hb));
  CHECK_EQ(hb.channelCount, 4);
  CHECK(hb.channels[0].open);
  CHECK(hb.channels[1].open);
  CHECK(!hb.channels[2].open);
  CHECK(hb.channels[3].open);
  CHECK_EQ(hb.channels[3].txRateFps, 300);
  CHECK_EQ(hb.channels[3].busState, BusState::BusOff);
  CHECK_EQ(hb.channels[3].txErrorCount, 0x99);
  CHECK_EQ(hb.channels[3].rxErrorCount, 0xAA);
}

EDT_TEST(frame_encode_decode_and_stream_parser_stress) {
  std::vector<uint8_t> wire;
  std::string err;

  // Illegal combinations rejected
  CanFrame badFdRtr;
  badFdRtr.protocol = Protocol::CanFd;
  badFdRtr.type = FrameType::Remote;
  CHECK(!encodeCanFrame(badFdRtr, wire, &err));

  CanFrame badCanBrs;
  badCanBrs.protocol = Protocol::Can;
  badCanBrs.brs = true;
  CHECK(!encodeCanFrame(badCanBrs, wire, &err));

  CanFrame badStdId;
  badStdId.id = 0x800;
  CHECK(!encodeCanFrame(badStdId, wire, &err));

  CanFrame badFdDlc;
  badFdDlc.protocol = Protocol::CanFd;
  badFdDlc.dlc = 10;
  CHECK(!encodeCanFrame(badFdDlc, wire, &err));

  // Valid CANFD 64B BRS extended frame on channel 3
  CanFrame fd;
  fd.channel = 3;
  fd.id = 0x12345678u;
  fd.format = FrameFormat::Extended;
  fd.type = FrameType::Data;
  fd.protocol = Protocol::CanFd;
  fd.brs = true;
  fd.txMode = TransmitMode::SingleShot;
  fd.dlc = 64;
  for (uint8_t i = 0; i < 64; ++i) fd.data[i] = static_cast<uint8_t>(i ^ 0xA5);
  CHECK(encodeCanFrame(fd, wire));
  CHECK_EQ(wire.size(), size_t{72});

  // Classic remote frame
  CanFrame rtr;
  rtr.channel = 1;
  rtr.id = 0x123;
  rtr.format = FrameFormat::Standard;
  rtr.type = FrameType::Remote;
  rtr.protocol = Protocol::Can;
  rtr.dlc = 4;
  std::vector<uint8_t> rtrWire;
  CHECK(encodeCanFrame(rtr, rtrWire));
  CHECK_EQ(rtrWire.size(), size_t{8});  // remote wire payload is 0

  // Concatenate garbage + config + 17B heartbeat + fd + rtr + 32B heartbeat
  std::vector<uint8_t> stream = {0x11, 0x22, 0x49, 0x99, 0x5A, 0x01};
  const auto cfg = encodeReadDeviceInfo();
  stream.insert(stream.end(), cfg.begin(), cfg.end());
  const auto hb = hexVec("5A FF 00 00 00 00 00 00 00 00 20 00 00 00 00 00 A5");
  stream.insert(stream.end(), hb.begin(), hb.end());
  stream.insert(stream.end(), wire.begin(), wire.end());
  stream.insert(stream.end(), rtrWire.begin(), rtrWire.end());

  // Feed 1 byte at a time
  StreamParser parser;
  std::vector<ParsedPacket> out;
  for (uint8_t b : stream) parser.feed(&b, 1, out);

  CHECK_EQ(out.size(), size_t{4});
  CHECK_EQ(out[0].kind, ParsedPacket::Kind::Config);
  CHECK_EQ(out[1].kind, ParsedPacket::Kind::Heartbeat);
  CHECK_EQ(out[2].kind, ParsedPacket::Kind::CanFrame);
  CHECK_EQ(out[2].frame.channel, 3);
  CHECK_EQ(out[2].frame.id, 0x12345678u);
  CHECK(out[2].frame.brs);
  CHECK_EQ(out[2].frame.protocol, Protocol::CanFd);
  CHECK_EQ(out[2].frame.dlc, 64);
  CHECK_EQ(out[2].frame.data[63], static_cast<uint8_t>(63 ^ 0xA5));
  CHECK_EQ(out[3].kind, ParsedPacket::Kind::CanFrame);
  CHECK_EQ(out[3].frame.channel, 1);
  CHECK_EQ(out[3].frame.id, 0x123u);
  CHECK_EQ(out[3].frame.type, FrameType::Remote);
  CHECK(parser.droppedBytes() > 0);
}

EDT_TEST(bus_load_estimator_window_and_rates) {
  BusLoadEstimator est;
  CanFrame f;
  f.protocol = Protocol::Can;
  f.dlc = 8;
  // Classic CAN 500 kbps, 8-byte frame is ~127.6 bits -> ~255 us
  const double dur = BusLoadEstimator::estimateFrameDurationUs(f, 500000, 2000000);
  CHECK(dur > 200.0 && dur < 350.0);

  for (int i = 0; i < 100; ++i) {
    est.record(0, f, i % 2 == 0, 500000, 2000000, 1'000'000 + i * 1000);
  }
  const auto st = est.query(0, 1'200'000);
  CHECK_EQ(st.txFps, 50);
  CHECK_EQ(st.rxFps, 50);
  CHECK(st.busLoadPct > 1.0 && st.busLoadPct < 5.0);

  // After > 1 second without traffic, window clears to 0
  const auto empty = est.query(0, 3'000'000);
  CHECK_EQ(empty.txFps, 0);
  CHECK_EQ(empty.rxFps, 0);
  CHECK(empty.busLoadPct == 0.0);
}

EDT_TEST(dev_config_533b_protocol_crc_serialize_and_padding) {
  // Standard Modbus CRC16 check vector ("123456789" -> 0x4B37).
  const uint8_t crcVec[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
  CHECK_EQ(modbusCrc16(crcVec, sizeof(crcVec)), uint16_t{0x4B37});

  CHECK_EQ(devConfigPageCount(1), uint16_t{1});
  CHECK_EQ(devConfigPageCount(2), uint16_t{1});
  CHECK_EQ(devConfigPageCount(4), uint16_t{2});

  // 11-byte read requests matching UCANFD to CANFDNET Tool V1.0.2
  const auto req0 = encodeDevConfigReadReq(0);
  CHECK_EQ(bytes::toHex(req0.data(), req0.size()), "49 3B 00 00 00 01 00 00 00 45 2E");
  const auto req1 = encodeDevConfigReadReq(1);
  CHECK_EQ(bytes::toHex(req1.data(), req1.size()), "49 3B 00 00 01 01 00 00 00 45 2E");

  // Full 552-byte DEV struct serialization & deserialization round-trip
  DevConfig dev{};
  std::memcpy(dev.softVer.data(), "V2.1", 4);
  std::memcpy(dev.model.data(), "UCANFD-100\0\0", 12);
  dev.serialDate = {0x05, 0x29, 0x56, 0x2E};
  dev.serialCpuId = {0xA5D9B9C1u, 0x11223344u, 0xAABBCCDDu};
  std::memcpy(dev.bootVer.data(), "V1.0", 4);
  dev.protocolVer = 1;

  dev.channels[0].canTypeFilter = kDevCanTypeFdBit | kDevCanNonIsoBit | kDevCanFilterEnBit;
  dev.channels[0].enableFlag = 1;
  dev.channels[0].baud.selfFlag = 1;
  dev.channels[0].baud.arbitData = 0x22;
  dev.channels[0].baud.arbSjw = 0;
  dev.channels[0].baud.arbTseg1 = 13;
  dev.channels[0].baud.arbTseg2 = 4;
  dev.channels[0].baud.arbBrp = 3;
  dev.channels[0].baud.dataSjw = 0;
  dev.channels[0].baud.dataTseg1 = 7;
  dev.channels[0].baud.dataTseg2 = 2;
  dev.channels[0].baud.dataBrp = 1;
  dev.channels[0].filters[0].enFrameTypeMaskId = kDevFilterEnableBit | kDevFilterExtendedBit | 0x1FF0FFFFu;
  dev.channels[0].filters[0].id = 0x00030400u;

  dev.channels[3].canTypeFilter = 0x00;  // Classic CAN, ISO, filter off
  dev.channels[3].enableFlag = 1;
  dev.channels[3].filters[13].enFrameTypeMaskId = kDevFilterEnableBit | 0x7FFu;
  dev.channels[3].filters[13].id = 0x00000123u;

  const auto raw = serializeDevConfig(dev);
  CHECK_EQ(raw.size(), size_t{552});
  // Verify exact little-endian offsets for CPU ID, channel0/channel3, BRP, filters
  CHECK_EQ(raw[20], 0xC1);
  CHECK_EQ(raw[23], 0xA5);
  CHECK_EQ(raw[40], uint8_t(kDevCanTypeFdBit | kDevCanNonIsoBit | kDevCanFilterEnBit));  // 0x98
  CHECK_EQ(raw[41], 1);
  CHECK_EQ(raw[40 + 12], 3);  // arbBrp low byte
  CHECK_EQ(raw[40 + 13], 0);  // arbBrp high byte
  CHECK_EQ(raw[40 + 16 + 3], 0xDF);  // filter0 mask high byte with bit31|bit30 = 0xDF
  CHECK_EQ(raw[40 + 3 * 128 + 1], 1);

  DevConfig rt{};
  CHECK(deserializeDevConfig(raw.data(), raw.size(), rt));
  CHECK_EQ(devConfigModelString(rt), "UCANFD-100");
  CHECK_EQ(devConfigSoftVerString(rt), "V2.1");
  CHECK_EQ(devConfigBootVerString(rt), "V1.0");
  CHECK_EQ(rt.protocolVer, 1);
  CHECK_EQ(rt.serialCpuId[2], 0xAABBCCDDu);
  CHECK_EQ(rt.channels[0].canTypeFilter, uint8_t(0x98));
  CHECK_EQ(rt.channels[0].baud.arbTseg1, 13);
  CHECK_EQ(rt.channels[0].baud.arbBrp, uint16_t{3});
  CHECK_EQ(rt.channels[0].filters[0].id, 0x00030400u);

  // Encode 533-byte write packets (page 0 & page 1) and parse them via StreamParser 1 byte at a time
  const auto wr0 = encodeDevConfigWritePage(0, raw);
  const auto wr1 = encodeDevConfigWritePage(1, raw);
  CHECK_EQ(wr0.size(), size_t{533});
  CHECK_EQ(wr0[0], 0x49);
  CHECK_EQ(wr0[1], 0x3B);
  CHECK_EQ(wr0[2], 0x01);
  CHECK_EQ(wr0[5], 0x20);
  CHECK_EQ(wr0[6], 0x00);
  CHECK_EQ(wr0[531], 0x45);
  CHECK_EQ(wr0[532], 0x2E);
  // Bytes 512..551 live in page 1 payload[0..39] (ch3 filter[13].id starts at byte 548 -> offset 36)
  CHECK_EQ(wr1[7 + (40 + 3 * 128 + 16 + 13 * 8 + 4 - 512)], 0x23);
  CHECK_EQ(wr1[7 + (40 + 3 * 128 + 16 + 13 * 8 + 5 - 512)], 0x01);

  std::vector<uint8_t> mixed;
  mixed.insert(mixed.end(), req0.begin(), req0.end());
  mixed.insert(mixed.end(), wr0.begin(), wr0.end());
  const std::array<uint8_t, 11> ack = {0x49, 0x3B, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x45, 0x2E};
  mixed.insert(mixed.end(), ack.begin(), ack.end());
  const auto hb = hexVec("5A FF 00 00 00 00 00 00 00 00 20 04 00 00 00 00 A5");
  mixed.insert(mixed.end(), hb.begin(), hb.end());

  StreamParser parser;
  std::vector<ParsedPacket> pkts;
  for (uint8_t b : mixed) parser.feed(&b, 1, pkts);
  CHECK_EQ(pkts.size(), size_t{4});
  CHECK_EQ(pkts[0].kind, ParsedPacket::Kind::DevConfigAck);
  CHECK_EQ(pkts[0].devAck.op, 0x00);
  CHECK_EQ(pkts[1].kind, ParsedPacket::Kind::DevConfigPage);
  CHECK(pkts[1].devPage.crcValid);
  CHECK_EQ(pkts[1].devPage.page, uint16_t{0});
  CHECK_EQ(pkts[2].kind, ParsedPacket::Kind::DevConfigAck);
  CHECK_EQ(pkts[2].devAck.op, 0x01);
  CHECK_EQ(pkts[3].kind, ParsedPacket::Kind::Heartbeat);
  CHECK_EQ(pkts[3].heartbeat.bufStatus, uint8_t{0x04});
  CHECK_EQ(parser.droppedBytes(), size_t{0});

  // 1-channel USB-CDC 64-byte multiple TX padding
  std::vector<uint8_t> pad1(64, 0x5A);
  padUsbCdcTxIfNeeded(pad1, 1);
  CHECK_EQ(pad1.size(), size_t{68});
  CHECK_EQ(pad1[64], 0xFF);
  CHECK_EQ(pad1[67], 0xFF);

  std::vector<uint8_t> pad2(64, 0x5A);
  padUsbCdcTxIfNeeded(pad2, 2);
  CHECK_EQ(pad2.size(), size_t{64});

  std::vector<uint8_t> pad72(72, 0x5A);
  padUsbCdcTxIfNeeded(pad72, 1);
  CHECK_EQ(pad72.size(), size_t{72});

  // V1.1 18-byte (1-2ch) & 33-byte (4ch) XOR-checksummed heartbeats
  auto makeXor = [](const std::vector<uint8_t>& v, size_t n) {
    uint8_t x = 0;
    for (size_t i = 0; i < n; ++i) x ^= v[i];
    return x;
  };
  {
    // 18B V1.1 heartbeat with status_bus = 0x00 (no open flags)
    std::vector<uint8_t> hb18 = {0x5A, 0xFF, 0x01, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00,
                                 0x00, 0x00, 0x02, 0x03, 0x04, 0x00, 0x00, 0x00, 0xA5};
    hb18[16] = makeXor(hb18, 16);
    Heartbeat decoded{};
    CHECK(decodeHeartbeat(hb18.data(), hb18.size(), decoded));
    CHECK(decoded.isProtocolV11);
    CHECK(!decoded.hasOpenFlags);
    CHECK_EQ(decoded.bufStatus, uint8_t{0x02});
    CHECK_EQ(decoded.channels[0].txErrorCount, uint8_t{3});
    CHECK_EQ(decoded.channels[0].rxErrorCount, uint8_t{4});

    // Corrupted XOR fails
    std::vector<uint8_t> bad18 = hb18;
    bad18[16] ^= 0xFF;
    CHECK(!decodeHeartbeat(bad18.data(), bad18.size(), decoded));

    // StreamParser with protocolVer = 1 parses 18B and 33B V1.1 heartbeats
    std::vector<uint8_t> hb33(33, 0);
    hb33[0] = 0x5A;
    hb33[1] = 0xFE;
    hb33[18] = 0x20;  // ch0 open flag set
    hb33[20] = 0x01;
    hb33[31] = makeXor(hb33, 31);
    hb33[32] = 0xA5;

    CHECK(decodeHeartbeat(hb33.data(), hb33.size(), decoded));
    CHECK(decoded.isProtocolV11);
    CHECK(decoded.hasOpenFlags);
    CHECK(decoded.channels[0].open);

    StreamParser v11Parser;
    v11Parser.setProtocolVersion(1);
    std::vector<ParsedPacket> v11Out;
    std::vector<uint8_t> v11Stream;
    v11Stream.insert(v11Stream.end(), hb18.begin(), hb18.end());
    v11Stream.insert(v11Stream.end(), hb33.begin(), hb33.end());
    for (uint8_t b : v11Stream) v11Parser.feed(&b, 1, v11Out);
    CHECK_EQ(v11Out.size(), size_t{2});
    CHECK_EQ(v11Out[0].kind, ParsedPacket::Kind::Heartbeat);
    CHECK(v11Out[0].heartbeat.isProtocolV11);
    CHECK(!v11Out[0].heartbeat.hasOpenFlags);
    CHECK_EQ(v11Out[1].kind, ParsedPacket::Kind::Heartbeat);
    CHECK(v11Out[1].heartbeat.isProtocolV11);
    CHECK(v11Out[1].heartbeat.hasOpenFlags);
    CHECK_EQ(v11Parser.droppedBytes(), size_t{0});

    // Real UCANFD-100K write ACK (with [5..6] == 20 00) + V1.1 18B heartbeat
    const auto realAckAndHb = hexVec(
        "49 3B 01 00 00 20 00 56 32 45 2E "
        "5A FF 00 00 00 00 00 00 00 00 20 00 00 00 00 00 85 A5");
    StreamParser hwParser;
    hwParser.setProtocolVersion(1);
    std::vector<ParsedPacket> hwOut;
    for (uint8_t b : realAckAndHb) hwParser.feed(&b, 1, hwOut);
    CHECK_EQ(hwOut.size(), size_t{2});
    CHECK_EQ(hwOut[0].kind, ParsedPacket::Kind::DevConfigAck);
    CHECK_EQ(hwOut[0].devAck.op, uint8_t{0x01});
    CHECK_EQ(hwOut[1].kind, ParsedPacket::Kind::Heartbeat);
    CHECK(hwOut[1].heartbeat.isProtocolV11);
    CHECK(hwOut[1].heartbeat.hasOpenFlags);
    CHECK(hwOut[1].heartbeat.channels[0].open);
    CHECK_EQ(hwParser.droppedBytes(), size_t{0});
  }
}

EDT_TEST_MAIN()
