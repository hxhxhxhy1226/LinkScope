#pragma once
// Device transports used by one channel runtime (docs/ARCHITECTURE.md "传输与字节规则").
// Each transport owns its OS handles, buffers, I/O threads and cancel signals.
//
// Threading contract (the engine relies on every point):
//  * open(), start(), write(), shutdown() and the destructor are called only from the
//    channel's worker thread, one at a time.
//  * requestStop() may be called from any thread, including while the engine holds its
//    global lock; it never blocks and never waits for a thread.
//  * Sink callbacks run on the transport's own I/O thread(s) only after start() and stop
//    before shutdown() returns. They are never invoked from inside requestStop(),
//    write() or shutdown(). A callback must not call shutdown() or destroy the transport.
//  * After onStopped() returns, the I/O thread that called it exits without touching the
//    sink again (other I/O threads of the same transport may still deliver until
//    shutdown()).
//  * shutdown() waits (bounded) for the I/O threads, then closes handles. It returns
//    false if pending OS I/O did not finish in time; the transport then deliberately
//    keeps the memory the OS may still write to, and the engine leaks the object
//    instead of destroying it.
//  * All times passed to the sink are edt::clock::monotonicUs().

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "project/project.h"

namespace edt::hal {

class CanTransport;
struct CanFrameEvent;
struct CanDeviceStatus;

struct Error {
  // Stable codes used by the API and UI:
  //  port_not_found, port_busy, unsupported_settings, device_lost, write_timeout,
  //  io_error, host_not_found, connect_timeout, connection_refused, connection_reset,
  //  connection_closed, address_in_use, address_not_available, access_denied,
  //  peer_not_connected, peer_limit, no_remote, datagram_too_large, cancelled,
  //  stopping, network_unreachable, jlink_not_found, rtt_connect_failed
  std::string code;
  std::string message;  // Chinese, user-facing; includes the OS text where useful
};

struct Endpoint {
  std::string localAddress;   // network channels; actual bound address
  uint16_t localPort = 0;     // actual port (also when 0 was configured)
  std::string remoteAddress;  // tcpClient: resolved server address; udp: configured remote
  uint16_t remotePort = 0;
};

struct Peer {
  uint64_t peerId = 0;  // tcpServer: unique for the whole process, never reused
  std::string remoteAddress;
  uint16_t remotePort = 0;
};

struct RxInfo {
  uint64_t peerId = 0;          // tcpServer: the connection the bytes came from
  std::string remoteAddress;    // tcpServer peer, udp datagram source
  uint16_t remotePort = 0;
  bool truncated = false;       // udp: datagram larger than the receive buffer
};

class Sink {
 public:
  virtual ~Sink() = default;
  // serial/tcp: one chunk of the byte stream (never empty); udp: one whole datagram
  // (may be empty, a zero-length datagram is valid).
  virtual void onReceive(const RxInfo& info, const uint8_t* data, size_t len, int64_t monoUs) = 0;
  // At least every 100 ms while running (serial: after every empty read), so the engine
  // can detect RTU silence and Modbus deadlines without its own timer.
  virtual void onTick(int64_t monoUs) = 0;
  virtual void onPeerConnected(const Peer& peer, int64_t monoUs) = 0;
  // reason.code: connection_closed (orderly FIN), connection_reset, io_error, stopping
  virtual void onPeerDisconnected(uint64_t peerId, const Error& reason, int64_t monoUs) = 0;
  // An incoming connection over the peer limit was accepted and closed at once.
  virtual void onPeerRejected(const Peer& peer, const Error& reason, int64_t monoUs) = 0;
  // Serial line errors from ClearCommError: "framing", "parity", "overrun",
  // "rxOverflow", "break". Only called when at least one is set.
  virtual void onLineError(const std::vector<std::string>& errors, int64_t monoUs) = 0;
  // Optional CAN/CANFD callbacks (unused by stream/datagram transports).
  virtual void onCanFrame(const CanFrameEvent&, int64_t) {}
  virtual void onCanStatus(const CanDeviceStatus&, int64_t) {}
  // The transport stopped on its own: orderly EOF from the tcpClient peer
  // (orderly = true, reason.code connection_closed) or a failure (device removed,
  // connection reset, listening socket failed). Called at most once, never after
  // requestStop().
  virtual void onStopped(bool orderly, const Error& reason, int64_t monoUs) = 0;
};

struct WriteResult {
  size_t bytesWritten = 0;     // confirmed by the OS; may be less than requested
  std::optional<Error> error;  // set when not everything was written
  std::string remoteAddress;   // udp/tcpServer: where the bytes went
  uint16_t remotePort = 0;
  // False when cancelled I/O never completed: bytesWritten is only the confirmed
  // lower bound, and the operation must report its final total as null.
  bool bytesWrittenKnown = true;
};

class Transport {
 public:
  virtual ~Transport() = default;

  // Blocking. Must return within about 200 ms after `cancel` becomes true (then with
  // code "cancelled") and must release everything it acquired when it fails.
  virtual std::optional<Error> open(const std::atomic<bool>& cancel, Endpoint& endpoint) = 0;

  // After a successful open(): start the I/O thread(s). Throws if a thread cannot
  // start, so the engine reports failed open instead of a non-functional Running.
  virtual void start(Sink* sink) = 0;

  // Blocking write of the whole buffer (udp: exactly one datagram, len may be 0).
  // tcpServer: peerId selects the connection (error peer_not_connected if unknown or
  // gone); other transports ignore it. Returns early with the confirmed byte count when
  // requestStop() is called (error "stopping") or the write times out
  // (error "write_timeout"). Data is copied into transport-owned memory first.
  virtual WriteResult write(uint64_t peerId, const uint8_t* data, size_t len) = 0;

  // Never blocks: refuse new writes, signal stop events, CancelIoEx pending I/O.
  virtual void requestStop() = 0;

  // Sets DTR and/or RTS on the channel worker, serialized with open/write/shutdown.
  // requestStop() may run concurrently. Non-serial transports return "unsupported".
  virtual std::optional<Error> setModemLines(std::optional<bool> dtr, std::optional<bool> rts) {
    (void)dtr;
    (void)rts;
    return Error{"unsupported", "当前通道类型不支持 DTR/RTS 引脚控制"};
  }

  // See the threading contract above. Idempotent.
  virtual bool shutdown(int timeoutMs) = 0;

  // Non-null only for CAN/CANFD transports.
  virtual CanTransport* asCanTransport() { return nullptr; }
};

struct SerialReadTimeouts {
  uint32_t intervalMs = 4;         // COMMTIMEOUTS.ReadIntervalTimeout
  uint32_t totalMultiplierMs = 0;  // COMMTIMEOUTS.ReadTotalTimeoutMultiplier
  uint32_t totalConstantMs = 45;   // COMMTIMEOUTS.ReadTotalTimeoutConstant
};

// Computes baud-rate-adapted Win32 read timeouts so bursts coalesce in the driver
// without splitting the first byte, while empty reads still wake onTick() <= 50 ms.
SerialReadTimeouts computeSerialReadTimeouts(const project::SerialSettings& settings);

std::unique_ptr<Transport> makeSerialTransport(const project::SerialSettings& settings);
std::unique_ptr<Transport> makeTcpClientTransport(const project::TcpClientSettings& settings);
// SEGGER RTT Terminal (up/down channel 0). USB owns a local Commander session.
// Bridge uses the raw RTT socket of an existing debug session.
std::unique_ptr<Transport> makeJLinkRttTransport(const project::JLinkRttSettings& settings);

struct JLinkDeviceInfo {
  std::string manufacturer;  // "ST", "GigaDevice", "NXP", ...
  std::string name;          // "STM32F103C8"
  std::string core;          // "Cortex-M3", "Cortex-M4", ...
  uint32_t flashKB = 0;      // Flash size in KB
  uint32_t ramKB = 0;        // RAM size in KB
};

struct JLinkDeviceCatalog {
  std::string source;  // "jlink_dll" or "builtin"
  size_t total = 0;
  size_t matched = 0;
  std::vector<std::string> manufacturers;
  std::vector<std::string> cores;
  std::vector<JLinkDeviceInfo> devices;
};

// Queries the official SEGGER J-Link device database via trusted JLink_x64.dll
// (loaded once and cached in memory; never opens USB probes) with a curated built-in
// fallback when SEGGER J-Link software is not installed. Never throws.
JLinkDeviceCatalog queryJLinkDevices(std::string_view manufacturer,
                                     std::string_view core,
                                     std::string_view query,
                                     size_t limit = 300);
// peerIds: process-wide counter; each accepted connection takes ++*peerIds.
std::unique_ptr<Transport> makeTcpServerTransport(const project::TcpServerSettings& settings,
                                                  std::atomic<uint64_t>* peerIds, size_t maxPeers);
// maxDatagram: receive buffer size and send limit (65507 in the product; tests use small
// values to exercise truncation).
std::unique_ptr<Transport> makeUdpTransport(const project::UdpSettings& settings, size_t maxDatagram);

struct SerialPortInfo {
  std::string portName;      // "COM3"
  std::string friendlyName;  // "USB-SERIAL CH340 (COM3)"; may equal portName
};
// SetupAPI (Ports class and GUID_DEVINTERFACE_COMPORT) merged with
// HKLM\HARDWARE\DEVICEMAP\SERIALCOMM; only COM<n> names; sorted by number; empty when
// there are none. Never throws.
std::vector<SerialPortInfo> enumerateSerialPorts();

// WSAStartup(2.2) once per process; safe to call repeatedly. False if Winsock failed.
bool initNetworking();

}  // namespace edt::hal
