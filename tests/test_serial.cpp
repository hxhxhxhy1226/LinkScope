// Serial transport tests that need no hardware.
//
// No virtual serial pair (e.g. com0com) is installed on the build machine and none may be
// installed for the tests, so data I/O, line errors, write timeouts, requestStop during a
// blocked write, a blocking CreateFileW (Bluetooth SPP) and device removal are not
// exercised here. Real enumerated ports are never opened (opening raises DTR, which can
// reset or disturb an attached device). Covered: enumeration, error mapping for missing
// ports and invalid names/settings, cancellation, the lifecycle without an open port and
// handle hygiene across failed opens.

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "core/clock.h"
#include "hal/serial_control_internal.h"
#include "hal/transport.h"
#include "testing.h"

namespace {

using edt::hal::Endpoint;
using edt::hal::SerialPortInfo;
using edt::project::SerialSettings;

void note(const std::string& s) {
  std::printf("  %s\n", s.c_str());
  std::fflush(stdout);
}

// Same rule as the transport: "COM<n>", n in 1..9999 without a leading zero.
unsigned comNumberOf(const std::string& name) {
  if (name.size() < 4 || name.size() > 7 || name.compare(0, 3, "COM") != 0 || name[3] == '0') return 0;
  unsigned n = 0;
  for (size_t i = 3; i < name.size(); ++i) {
    if (name[i] < '0' || name[i] > '9') return 0;
    n = n * 10 + static_cast<unsigned>(name[i] - '0');
  }
  return n;
}

// A COM number from 200 up that no driver currently reports.
std::string unusedPort() {
  const auto list = edt::hal::enumerateSerialPorts();
  for (unsigned n = 200; n < 10000; ++n) {
    const std::string name = "COM" + std::to_string(n);
    bool used = false;
    for (const auto& p : list) used = used || p.portName == name;
    if (!used) return name;
  }
  return "COM9999";
}

SerialSettings settingsFor(const std::string& port) {
  SerialSettings s;
  s.portName = port;
  return s;
}

int64_t msSince(int64_t startUs) { return (edt::clock::monotonicUs() - startUs) / 1000; }

DWORD handleCount() {
  DWORD n = 0;
  GetProcessHandleCount(GetCurrentProcess(), &n);
  return n;
}

bool contains(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

std::string describe(const std::optional<edt::hal::Error>& err) {
  return err ? err->code + " " + err->message : std::string("ok");
}

}  // namespace

EDT_TEST(enumeration_sorted_unique_and_well_formed) {
  std::vector<SerialPortInfo> list;
  bool threw = false;
  try {
    list = edt::hal::enumerateSerialPorts();
  } catch (...) {
    threw = true;
  }
  CHECK(!threw);
  note(std::to_string(list.size()) + " port(s)");
  unsigned previous = 0;
  for (const auto& p : list) {
    note(p.portName + " | " + p.friendlyName);
    const unsigned n = comNumberOf(p.portName);
    CHECK(n != 0);
    CHECK_EQ(p.portName, "COM" + std::to_string(n));
    CHECK(n > previous);  // sorted by number and unique
    CHECK(!p.friendlyName.empty());
    previous = n;
  }
}

EDT_TEST(open_missing_port_reports_port_not_found) {
  const std::string port = unusedPort();
  note("using " + port);
  // Lower case is accepted and reported under the canonical name.
  std::string lower = port;
  for (char& c : lower) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
  for (const std::string& name : {port, lower}) {
    auto t = edt::hal::makeSerialTransport(settingsFor(name));
    std::atomic<bool> cancel{false};
    Endpoint ep;
    const int64_t start = edt::clock::monotonicUs();
    const auto err = t->open(cancel, ep);
    const int64_t ms = msSince(start);
    note(name + " -> " + describe(err) + " (" + std::to_string(ms) + " ms)");
    CHECK(err.has_value());
    CHECK_EQ(err->code, std::string("port_not_found"));
    CHECK(contains(err->message, "不存在"));
    CHECK(contains(err->message, port));
    CHECK(ms < 2000);
    CHECK(t->shutdown(1000));
    CHECK(t->shutdown(1000));  // idempotent
  }
}

EDT_TEST(open_invalid_port_name_reports_port_not_found) {
  const char* const names[] = {"", "COM0", "COM01", "LPT1", "COM3X", "\\\\.\\COM3", "COM12345", "NUL", "COM 3"};
  for (const char* name : names) {
    auto t = edt::hal::makeSerialTransport(settingsFor(name));
    std::atomic<bool> cancel{false};
    Endpoint ep;
    const auto err = t->open(cancel, ep);
    note(std::string("\"") + name + "\" -> " + describe(err));
    CHECK(err.has_value());
    CHECK_EQ(err->code, std::string("port_not_found"));
    CHECK(contains(err->message, "串口名称无效"));
    CHECK(t->shutdown(1000));
  }
}

EDT_TEST(invalid_settings_rejected_before_opening) {
  // On a missing port: unsupported_settings (not port_not_found) proves the settings are
  // checked before CreateFileW.
  const std::string port = unusedPort();
  std::vector<SerialSettings> bad(8, settingsFor(port));
  bad[0].dataBits = 9;
  bad[1].dataBits = 4;
  bad[2].baudRate = 0;
  bad[3].parity = static_cast<edt::project::Parity>(9);
  bad[4].stopBits = static_cast<edt::project::StopBits>(7);
  bad[5].dataBits = 5;
  bad[5].stopBits = edt::project::StopBits::Two;
  bad[6].dataBits = 8;
  bad[6].stopBits = edt::project::StopBits::OnePointFive;
  bad[7].flowControl = static_cast<edt::project::FlowControl>(7);
  for (const auto& s : bad) {
    auto t = edt::hal::makeSerialTransport(s);
    std::atomic<bool> cancel{false};
    Endpoint ep;
    const auto err = t->open(cancel, ep);
    note(describe(err));
    CHECK(err.has_value());
    CHECK_EQ(err->code, std::string("unsupported_settings"));
    CHECK(contains(err->message, port));
    CHECK(t->shutdown(1000));
  }
}

EDT_TEST(preset_cancel_returns_cancelled) {
  auto t = edt::hal::makeSerialTransport(settingsFor(unusedPort()));
  std::atomic<bool> cancel{true};
  Endpoint ep;
  const int64_t start = edt::clock::monotonicUs();
  const auto err = t->open(cancel, ep);
  const int64_t ms = msSince(start);
  CHECK(err.has_value());
  CHECK_EQ(err->code, std::string("cancelled"));
  CHECK(ms < 50);
  CHECK(t->shutdown(1000));
}

// CreateFileW on a missing port returns at once, so this races the cancel against the
// failure: either outcome is fine, but open() must return promptly and clean up.
EDT_TEST(cancel_during_open_returns_promptly) {
  const std::string port = unusedPort();
  for (int i = 0; i < 5; ++i) {
    auto t = edt::hal::makeSerialTransport(settingsFor(port));
    std::atomic<bool> cancel{false};
    Endpoint ep;
    std::thread canceller([&cancel] {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      cancel = true;
    });
    const int64_t start = edt::clock::monotonicUs();
    const auto err = t->open(cancel, ep);
    const int64_t ms = msSince(start);
    canceller.join();
    note(describe(err) + " (" + std::to_string(ms) + " ms)");
    CHECK(err.has_value());
    CHECK(err->code == "cancelled" || err->code == "port_not_found");
    CHECK(ms < 300);
    CHECK(t->shutdown(1000));
  }
}

EDT_TEST(lifecycle_without_open) {
  const uint8_t data[4] = {1, 2, 3, 4};
  auto t = edt::hal::makeSerialTransport(settingsFor(unusedPort()));
  const auto linesBefore = t->setModemLines(true, std::nullopt);
  CHECK(linesBefore.has_value());
  CHECK_EQ(linesBefore->code, std::string("io_error"));
  const auto before = t->write(0, data, sizeof(data));
  CHECK(before.error.has_value());
  CHECK_EQ(before.error->code, std::string("io_error"));
  CHECK_EQ(before.bytesWritten, size_t{0});
  t->requestStop();
  t->requestStop();  // repeatable, never blocks
  const auto after = t->write(0, data, sizeof(data));
  CHECK(after.error.has_value());
  CHECK_EQ(after.error->code, std::string("stopping"));
  CHECK_EQ(after.bytesWritten, size_t{0});
  std::atomic<bool> cancel{false};
  Endpoint ep;
  const auto err = t->open(cancel, ep);  // a stopped transport does not open
  CHECK(err.has_value());
  CHECK_EQ(err->code, std::string("cancelled"));
  CHECK(t->shutdown(0));
  CHECK(t->shutdown(0));
}

EDT_TEST(failed_opens_do_not_leak_handles) {
  const std::string port = unusedPort();
  auto cycle = [&port] {
    auto t = edt::hal::makeSerialTransport(settingsFor(port));
    std::atomic<bool> cancel{false};
    Endpoint ep;
    const auto err = t->open(cancel, ep);
    const bool expected = err && err->code == "port_not_found";
    return t->shutdown(1000) && expected;
  };
  cycle();  // warm up lazily created process state
  Sleep(200);
  const DWORD before = handleCount();
  int good = 0;
  for (int i = 0; i < 20; ++i) good += cycle() ? 1 : 0;
  Sleep(200);  // let the detached open helpers exit
  const DWORD after = handleCount();
  note("handles before " + std::to_string(before) + ", after " + std::to_string(after));
  CHECK_EQ(good, 20);
  CHECK(after <= before + 4);
}

EDT_TEST(read_timeouts_scale_with_baud_and_clamp_safely) {
  auto make = [](uint32_t baud, int dataBits = 8,
                 edt::project::Parity parity = edt::project::Parity::None,
                 edt::project::StopBits stop = edt::project::StopBits::One) {
    SerialSettings s;
    s.portName = "COM3";
    s.baudRate = baud;
    s.dataBits = dataBits;
    s.parity = parity;
    s.stopBits = stop;
    return edt::hal::computeSerialReadTimeouts(s);
  };

  // High baud rates clamp at lower bound 4 ms and never use Win32 MAXDWORD immediate-1B return.
  for (uint32_t baud : {19200u, 115200u, 921600u, 1000000u, 2000000u, 3000000u, 6000000u, 12000000u}) {
    const auto t = make(baud);
    CHECK(t.intervalMs != MAXDWORD);
    CHECK(t.totalMultiplierMs == 0);
    CHECK(t.intervalMs == 4);
    CHECK(t.totalConstantMs >= 40 && t.totalConstantMs <= 50);
  }

  // 9600 8N1 (10 bits): 10000/9600 * 3.5 = 3.65 ms -> ceil 4 ms.
  CHECK_EQ(make(9600).intervalMs, uint32_t{4});
  // 9600 8E1 (11 bits): 11000/9600 * 3.5 = 4.01 ms -> ceil 5 ms.
  CHECK_EQ(make(9600, 8, edt::project::Parity::Even, edt::project::StopBits::One).intervalMs, uint32_t{5});
  // 4800 8N1 (10 bits): 10000/4800 * 3.5 = 7.29 ms -> ceil 8 ms.
  CHECK_EQ(make(4800).intervalMs, uint32_t{8});
  // 2400 8N1 (10 bits): 10000/2400 * 3.5 = 14.58 ms -> ceil 15 ms.
  CHECK_EQ(make(2400).intervalMs, uint32_t{15});
  // 1200 8N1 (10 bits): 29.17 ms -> clamped at upper bound 20 ms (still > 2x char time at 1200 8E2).
  const auto slow = make(1200);
  CHECK_EQ(slow.intervalMs, uint32_t{20});
  CHECK(slow.intervalMs < slow.totalConstantMs);
  // Defensive extreme low / zero baud rate never overflows or exceeds upper clamp.
  CHECK_EQ(make(300).intervalMs, uint32_t{20});
  CHECK_EQ(make(0).intervalMs, uint32_t{20});
  CHECK_EQ(make(0).totalMultiplierMs, uint32_t{0});
}

EDT_TEST(modem_lines_reject_unopened_and_stopped_transport_without_touching_a_port) {
  for (edt::project::FlowControl flow : {edt::project::FlowControl::None,
                                       edt::project::FlowControl::Software,
                                       edt::project::FlowControl::Hardware}) {
    SerialSettings settings;
    settings.portName = "COM1";  // deliberately never opened, even if this machine has it
    settings.flowControl = flow;
    auto t = edt::hal::makeSerialTransport(settings);
    const std::vector<std::pair<std::optional<bool>, std::optional<bool>>> requests = {
        {false, std::nullopt}, {std::nullopt, false}, {false, false}, {true, true}};
    for (const auto& request : requests) {
      const auto error = t->setModemLines(request.first, request.second);
      CHECK(error.has_value());
      CHECK_EQ(error->code, std::string("io_error"));
    }
    const int64_t before = edt::clock::monotonicUs();
    t->requestStop();
    CHECK(msSince(before) < 100);
    for (const auto& request : requests) {
      const auto error = t->setModemLines(request.first, request.second);
      CHECK(error.has_value());
      CHECK_EQ(error->code, std::string("stopping"));
    }
    CHECK(t->shutdown(0));
    CHECK(t->shutdown(0));
    const auto error = t->setModemLines(false, false);
    CHECK(error.has_value());
    CHECK_EQ(error->code, std::string("stopping"));
  }
}

EDT_TEST(unopened_modem_control_lifecycle_releases_its_events_without_handle_leaks) {
  SerialSettings settings;
  settings.portName = "COM1";  // no CreateFileW, no real serial/USB access
  {
    auto warmup = edt::hal::makeSerialTransport(settings);
    CHECK(warmup->shutdown(0));
  }
  const DWORD before = handleCount();
  for (int i = 0; i < 32; ++i) {
    auto t = edt::hal::makeSerialTransport(settings);
    CHECK(t->setModemLines(false, false).has_value());
    CHECK(t->shutdown(0));
  }
  CHECK(handleCount() <= before + 2);
}

namespace {

using edt::hal::detail::SerialControlApi;
using edt::hal::detail::SerialControlResult;
using edt::hal::detail::SerialControlState;
using edt::hal::detail::SerialControlStatus;

struct FakeControlDriver {
  bool resetOk = true;
  DWORD resetError = ERROR_INVALID_HANDLE;
  bool issueOk = true;
  DWORD issueError = ERROR_IO_PENDING;
  DWORD waitResult = WAIT_OBJECT_0;
  DWORD waitError = ERROR_INVALID_PARAMETER;
  bool cancelOk = true;
  DWORD cancelError = ERROR_NOT_FOUND;
  DWORD cancelWaitResult = WAIT_OBJECT_0;
  bool collectOk = true;
  DWORD collectError = ERROR_OPERATION_ABORTED;
  DWORD lastErr = 0;

  std::function<void()> onWait;
  std::function<void(OVERLAPPED*)> onIssue;
  std::function<void()> onCancel;

  int resetCalls = 0;
  int issueCalls = 0;
  int waitCalls = 0;
  int cancelCalls = 0;
  int cancelWaitCalls = 0;
  int collectCalls = 0;

  HANDLE seenPort = nullptr;
  HANDLE seenControlEvent = nullptr;
  HANDLE seenStopEvent = nullptr;
  DWORD seenCode = 0;
  DWORD seenWaitMs = 0;
  DWORD seenCancelWaitMs = 0;
  OVERLAPPED* seenIssueOv = nullptr;
  OVERLAPPED* seenCancelOv = nullptr;
  OVERLAPPED* seenCollectOv = nullptr;
  HANDLE seenOvEvent = nullptr;

  SerialControlApi api() {
    return SerialControlApi{
        this,
        [](void* ctx, HANDLE ev) -> bool {
          auto& f = *static_cast<FakeControlDriver*>(ctx);
          ++f.resetCalls;
          f.seenControlEvent = ev;
          if (!f.resetOk) f.lastErr = f.resetError;
          return f.resetOk;
        },
        [](void* ctx, HANDLE port, DWORD code, OVERLAPPED* ov) -> bool {
          auto& f = *static_cast<FakeControlDriver*>(ctx);
          ++f.issueCalls;
          f.seenPort = port;
          f.seenCode = code;
          f.seenIssueOv = ov;
          f.seenOvEvent = ov ? ov->hEvent : nullptr;
          if (f.onIssue) f.onIssue(ov);
          if (!f.issueOk) f.lastErr = f.issueError;
          return f.issueOk;
        },
        [](void* ctx, HANDLE ev, HANDLE stop, DWORD timeout) -> DWORD {
          auto& f = *static_cast<FakeControlDriver*>(ctx);
          ++f.waitCalls;
          f.seenControlEvent = ev;
          f.seenStopEvent = stop;
          f.seenWaitMs = timeout;
          if (f.onWait) f.onWait();
          if (f.waitResult == WAIT_FAILED) f.lastErr = f.waitError;
          return f.waitResult;
        },
        [](void* ctx, HANDLE port, OVERLAPPED* ov) -> bool {
          auto& f = *static_cast<FakeControlDriver*>(ctx);
          ++f.cancelCalls;
          f.seenPort = port;
          f.seenCancelOv = ov;
          if (f.onCancel) f.onCancel();
          if (!f.cancelOk) f.lastErr = f.cancelError;
          return f.cancelOk;
        },
        [](void* ctx, HANDLE ev, DWORD timeout) -> DWORD {
          auto& f = *static_cast<FakeControlDriver*>(ctx);
          ++f.cancelWaitCalls;
          f.seenControlEvent = ev;
          f.seenCancelWaitMs = timeout;
          return f.cancelWaitResult;
        },
        [](void* ctx, HANDLE port, OVERLAPPED* ov) -> bool {
          auto& f = *static_cast<FakeControlDriver*>(ctx);
          ++f.collectCalls;
          f.seenPort = port;
          f.seenCollectOv = ov;
          if (!f.collectOk) f.lastErr = f.collectError;
          return f.collectOk;
        },
        [](void* ctx) -> DWORD { return static_cast<FakeControlDriver*>(ctx)->lastErr; },
    };
  }
};

HANDLE fakeHandle(uintptr_t v) { return reinterpret_cast<HANDLE>(v); }

}  // namespace

EDT_TEST(serial_control_constants_and_native_api_are_valid) {
  const auto& native = edt::hal::detail::nativeSerialControlApi();
  CHECK(native.context == nullptr);
  CHECK(native.resetEvent != nullptr);
  CHECK(native.issue != nullptr);
  CHECK(native.waitControl != nullptr);
  CHECK(native.cancel != nullptr);
  CHECK(native.waitCancellation != nullptr);
  CHECK(native.collect != nullptr);
  CHECK(native.lastError != nullptr);
  CHECK_EQ(edt::hal::detail::kControlWaitMs, DWORD{1000});
  CHECK_EQ(edt::hal::detail::kControlCancelWaitMs, DWORD{1000});
  CHECK_EQ(edt::hal::detail::kSetDtrIoctl,
           DWORD{CTL_CODE(FILE_DEVICE_SERIAL_PORT, 9, METHOD_BUFFERED, FILE_ANY_ACCESS)});
  CHECK_EQ(edt::hal::detail::kClearDtrIoctl,
           DWORD{CTL_CODE(FILE_DEVICE_SERIAL_PORT, 10, METHOD_BUFFERED, FILE_ANY_ACCESS)});
  CHECK_EQ(edt::hal::detail::kSetRtsIoctl,
           DWORD{CTL_CODE(FILE_DEVICE_SERIAL_PORT, 12, METHOD_BUFFERED, FILE_ANY_ACCESS)});
  CHECK_EQ(edt::hal::detail::kClearRtsIoctl,
           DWORD{CTL_CODE(FILE_DEVICE_SERIAL_PORT, 13, METHOD_BUFFERED, FILE_ANY_ACCESS)});
}

EDT_TEST(serial_control_immediate_and_pending_success) {
  const HANDLE port = fakeHandle(0x1100);
  const HANDLE ctrlEv = fakeHandle(0x1200);
  const HANDLE stopEv = fakeHandle(0x1300);
  std::atomic<bool> stopping{false};

  // Immediate synchronous completion skips wait/cancel/collect.
  {
    SerialControlState state;
    FakeControlDriver drv;
    drv.issueOk = true;
    const auto r = edt::hal::detail::runSerialLineControl(
        state, port, ctrlEv, stopEv, stopping, edt::hal::detail::kSetDtrIoctl, drv.api());
    CHECK(r.status == SerialControlStatus::Succeeded);
    CHECK_EQ(r.error, DWORD{0});
    CHECK(!r.timedOut);
    CHECK(!state.stuck.load());
    CHECK_EQ(drv.resetCalls, 1);
    CHECK_EQ(drv.issueCalls, 1);
    CHECK_EQ(drv.waitCalls, 0);
    CHECK_EQ(drv.cancelCalls, 0);
    CHECK_EQ(drv.cancelWaitCalls, 0);
    CHECK_EQ(drv.collectCalls, 0);
    CHECK(drv.seenPort == port);
    CHECK(drv.seenOvEvent == ctrlEv);
    CHECK(drv.seenIssueOv == &state.overlapped);
    CHECK_EQ(drv.seenCode, edt::hal::detail::kSetDtrIoctl);
  }

  // Pending completion waits up to 1 s, collects result, never cancels.
  {
    SerialControlState state;
    FakeControlDriver drv;
    drv.issueOk = false;
    drv.issueError = ERROR_IO_PENDING;
    drv.waitResult = WAIT_OBJECT_0;
    drv.collectOk = true;
    const auto r = edt::hal::detail::runSerialLineControl(
        state, port, ctrlEv, stopEv, stopping, edt::hal::detail::kClearRtsIoctl, drv.api());
    CHECK(r.status == SerialControlStatus::Succeeded);
    CHECK_EQ(r.error, DWORD{0});
    CHECK(!r.timedOut);
    CHECK(!state.stuck.load());
    CHECK_EQ(drv.resetCalls, 1);
    CHECK_EQ(drv.issueCalls, 1);
    CHECK_EQ(drv.waitCalls, 1);
    CHECK_EQ(drv.seenWaitMs, DWORD{1000});
    CHECK(drv.seenStopEvent == stopEv);
    CHECK_EQ(drv.cancelCalls, 0);
    CHECK_EQ(drv.cancelWaitCalls, 0);
    CHECK_EQ(drv.collectCalls, 1);
    CHECK(drv.seenCollectOv == &state.overlapped);
  }
}

EDT_TEST(serial_control_preflight_reset_and_issue_errors) {
  const HANDLE port = fakeHandle(0x2100);
  const HANDLE ctrlEv = fakeHandle(0x2200);
  const HANDLE stopEv = fakeHandle(0x2300);

  // Stopping preset returns Stopping with zero API calls.
  {
    SerialControlState state;
    FakeControlDriver drv;
    std::atomic<bool> stopping{true};
    const auto r = edt::hal::detail::runSerialLineControl(
        state, port, ctrlEv, stopEv, stopping, edt::hal::detail::kSetDtrIoctl, drv.api());
    CHECK(r.status == SerialControlStatus::Stopping);
    CHECK_EQ(r.error, DWORD{ERROR_OPERATION_ABORTED});
    CHECK(!state.stuck.load());
    CHECK_EQ(drv.resetCalls, 0);
    CHECK_EQ(drv.issueCalls, 0);
  }

  // Invalid handles fail cleanly before any Win32 call.
  {
    SerialControlState state;
    FakeControlDriver drv;
    std::atomic<bool> stopping{false};
    for (const auto& [p, c, s] : std::vector<std::tuple<HANDLE, HANDLE, HANDLE>>{
             {nullptr, ctrlEv, stopEv},
             {INVALID_HANDLE_VALUE, ctrlEv, stopEv},
             {port, nullptr, stopEv},
             {port, ctrlEv, nullptr}}) {
      const auto r = edt::hal::detail::runSerialLineControl(
          state, p, c, s, stopping, edt::hal::detail::kSetDtrIoctl, drv.api());
      CHECK(r.status == SerialControlStatus::Failed);
      CHECK_EQ(r.error, DWORD{ERROR_INVALID_HANDLE});
      CHECK(!state.stuck.load());
    }
    CHECK_EQ(drv.resetCalls, 0);
    CHECK_EQ(drv.issueCalls, 0);
  }

  // ResetEvent error stops before issue.
  {
    SerialControlState state;
    FakeControlDriver drv;
    drv.resetOk = false;
    drv.resetError = ERROR_ACCESS_DENIED;
    std::atomic<bool> stopping{false};
    const auto r = edt::hal::detail::runSerialLineControl(
        state, port, ctrlEv, stopEv, stopping, edt::hal::detail::kSetDtrIoctl, drv.api());
    CHECK(r.status == SerialControlStatus::Failed);
    CHECK_EQ(r.error, DWORD{ERROR_ACCESS_DENIED});
    CHECK_EQ(drv.resetCalls, 1);
    CHECK_EQ(drv.issueCalls, 0);
    CHECK(!state.stuck.load());
  }

  // Immediate non-pending issue error (device gone) skips wait/cancel/collect.
  {
    SerialControlState state;
    FakeControlDriver drv;
    drv.issueOk = false;
    drv.issueError = ERROR_GEN_FAILURE;
    std::atomic<bool> stopping{false};
    const auto r = edt::hal::detail::runSerialLineControl(
        state, port, ctrlEv, stopEv, stopping, edt::hal::detail::kClearDtrIoctl, drv.api());
    CHECK(r.status == SerialControlStatus::Failed);
    CHECK_EQ(r.error, DWORD{ERROR_GEN_FAILURE});
    CHECK_EQ(drv.issueCalls, 1);
    CHECK_EQ(drv.waitCalls, 0);
    CHECK_EQ(drv.cancelCalls, 0);
    CHECK_EQ(drv.collectCalls, 0);
    CHECK(!state.stuck.load());
  }

  // Immediate ERROR_OPERATION_ABORTED while stopping maps to Stopping.
  {
    SerialControlState state;
    FakeControlDriver drv;
    std::atomic<bool> stopping{false};
    drv.issueOk = false;
    drv.issueError = ERROR_OPERATION_ABORTED;
    drv.onIssue = [&](OVERLAPPED*) { stopping.store(true); };
    const auto r = edt::hal::detail::runSerialLineControl(
        state, port, ctrlEv, stopEv, stopping, edt::hal::detail::kSetRtsIoctl, drv.api());
    CHECK(r.status == SerialControlStatus::Stopping);
    CHECK_EQ(r.error, DWORD{ERROR_OPERATION_ABORTED});
    CHECK(!state.stuck.load());
  }
}

EDT_TEST(serial_control_stop_timeout_wait_error_and_completion_wins) {
  const HANDLE port = fakeHandle(0x3100);
  const HANDLE ctrlEv = fakeHandle(0x3200);
  const HANDLE stopEv = fakeHandle(0x3300);

  // Stop interrupts pending wait; CancelIoEx finishes with ERROR_OPERATION_ABORTED -> Stopping, not stuck.
  {
    SerialControlState state;
    FakeControlDriver drv;
    std::atomic<bool> stopping{false};
    drv.issueOk = false;
    drv.issueError = ERROR_IO_PENDING;
    drv.waitResult = WAIT_OBJECT_0 + 1;
    drv.onWait = [&] { stopping.store(true); };
    drv.cancelWaitResult = WAIT_OBJECT_0;
    drv.collectOk = false;
    drv.collectError = ERROR_OPERATION_ABORTED;
    const auto r = edt::hal::detail::runSerialLineControl(
        state, port, ctrlEv, stopEv, stopping, edt::hal::detail::kSetDtrIoctl, drv.api());
    CHECK(r.status == SerialControlStatus::Stopping);
    CHECK_EQ(r.error, DWORD{ERROR_OPERATION_ABORTED});
    CHECK(!r.timedOut);
    CHECK(!state.stuck.load());
    CHECK_EQ(drv.cancelCalls, 1);
    CHECK_EQ(drv.cancelWaitCalls, 1);
    CHECK_EQ(drv.seenCancelWaitMs, DWORD{1000});
    CHECK_EQ(drv.collectCalls, 1);
  }

  // Completion wins over stop (CancelIoEx returns FALSE/ERROR_NOT_FOUND, collect succeeds).
  {
    SerialControlState state;
    FakeControlDriver drv;
    std::atomic<bool> stopping{false};
    drv.issueOk = false;
    drv.issueError = ERROR_IO_PENDING;
    drv.waitResult = WAIT_OBJECT_0 + 1;
    drv.onWait = [&] { stopping.store(true); };
    drv.cancelOk = false;
    drv.cancelError = ERROR_NOT_FOUND;
    drv.cancelWaitResult = WAIT_OBJECT_0;
    drv.collectOk = true;
    const auto r = edt::hal::detail::runSerialLineControl(
        state, port, ctrlEv, stopEv, stopping, edt::hal::detail::kSetDtrIoctl, drv.api());
    CHECK(r.status == SerialControlStatus::Succeeded);
    CHECK_EQ(r.error, DWORD{0});
    CHECK(!state.stuck.load());
  }

  // Timeout + successful cancellation -> Failed(ERROR_OPERATION_ABORTED, timedOut=true), NOT stuck.
  {
    SerialControlState state;
    FakeControlDriver drv;
    std::atomic<bool> stopping{false};
    drv.issueOk = false;
    drv.issueError = ERROR_IO_PENDING;
    drv.waitResult = WAIT_TIMEOUT;
    drv.cancelWaitResult = WAIT_OBJECT_0;
    drv.collectOk = false;
    drv.collectError = ERROR_OPERATION_ABORTED;
    const auto r = edt::hal::detail::runSerialLineControl(
        state, port, ctrlEv, stopEv, stopping, edt::hal::detail::kClearRtsIoctl, drv.api());
    CHECK(r.status == SerialControlStatus::Failed);
    CHECK_EQ(r.error, DWORD{ERROR_OPERATION_ABORTED});
    CHECK(r.timedOut);
    CHECK(!state.stuck.load());
    CHECK_EQ(drv.cancelCalls, 1);
    CHECK_EQ(drv.cancelWaitCalls, 1);
    CHECK_EQ(drv.collectCalls, 1);
  }

  // Completion wins over timeout!
  {
    SerialControlState state;
    FakeControlDriver drv;
    std::atomic<bool> stopping{false};
    drv.issueOk = false;
    drv.issueError = ERROR_IO_PENDING;
    drv.waitResult = WAIT_TIMEOUT;
    drv.cancelOk = false;
    drv.cancelError = ERROR_NOT_FOUND;
    drv.cancelWaitResult = WAIT_OBJECT_0;
    drv.collectOk = true;
    const auto r = edt::hal::detail::runSerialLineControl(
        state, port, ctrlEv, stopEv, stopping, edt::hal::detail::kSetRtsIoctl, drv.api());
    CHECK(r.status == SerialControlStatus::Succeeded);
    CHECK_EQ(r.error, DWORD{0});
    CHECK(!r.timedOut);
    CHECK(!state.stuck.load());
  }

  // WAIT_FAILED preserves waitError when cancellation aborts the I/O cleanly.
  {
    SerialControlState state;
    FakeControlDriver drv;
    std::atomic<bool> stopping{false};
    drv.issueOk = false;
    drv.issueError = ERROR_IO_PENDING;
    drv.waitResult = WAIT_FAILED;
    drv.waitError = ERROR_INVALID_HANDLE;
    drv.cancelWaitResult = WAIT_OBJECT_0;
    drv.collectOk = false;
    drv.collectError = ERROR_OPERATION_ABORTED;
    const auto r = edt::hal::detail::runSerialLineControl(
        state, port, ctrlEv, stopEv, stopping, edt::hal::detail::kSetDtrIoctl, drv.api());
    CHECK(r.status == SerialControlStatus::Failed);
    CHECK_EQ(r.error, DWORD{ERROR_INVALID_HANDLE});
    CHECK(!r.timedOut);
    CHECK(!state.stuck.load());
  }

  // WAIT_OBJECT_0 followed by non-incomplete driver error (device gone).
  {
    SerialControlState state;
    FakeControlDriver drv;
    std::atomic<bool> stopping{false};
    drv.issueOk = false;
    drv.issueError = ERROR_IO_PENDING;
    drv.waitResult = WAIT_OBJECT_0;
    drv.collectOk = false;
    drv.collectError = ERROR_DEVICE_NOT_CONNECTED;
    const auto r = edt::hal::detail::runSerialLineControl(
        state, port, ctrlEv, stopEv, stopping, edt::hal::detail::kSetDtrIoctl, drv.api());
    CHECK(r.status == SerialControlStatus::Failed);
    CHECK_EQ(r.error, DWORD{ERROR_DEVICE_NOT_CONNECTED});
    CHECK(!state.stuck.load());
  }
}

EDT_TEST(serial_control_stuck_forbids_reuse_and_survives_late_completion) {
  const HANDLE port = fakeHandle(0x4100);
  const HANDLE stopEv = fakeHandle(0x4300);

  // 1) Timeout where CancelIoEx never finishes -> Stuck, state.stuck=true, collect skipped.
  {
    SerialControlState state;
    FakeControlDriver drv;
    std::atomic<bool> stopping{false};
    drv.issueOk = false;
    drv.issueError = ERROR_IO_PENDING;
    drv.waitResult = WAIT_TIMEOUT;
    drv.cancelWaitResult = WAIT_TIMEOUT;
    const auto r1 = edt::hal::detail::runSerialLineControl(
        state, port, fakeHandle(0x4200), stopEv, stopping, edt::hal::detail::kSetDtrIoctl, drv.api());
    CHECK(r1.status == SerialControlStatus::Stuck);
    CHECK_EQ(r1.error, DWORD{ERROR_IO_INCOMPLETE});
    CHECK(r1.timedOut);
    CHECK(state.stuck.load());
    CHECK_EQ(drv.cancelCalls, 1);
    CHECK_EQ(drv.cancelWaitCalls, 1);
    CHECK_EQ(drv.collectCalls, 0);

    // Sentinel written to overlapped must not be touched by any repeat call.
    state.overlapped.Internal = 0xCAFEBABE;
    FakeControlDriver repeat;
    const auto r2 = edt::hal::detail::runSerialLineControl(
        state, port, fakeHandle(0x4200), stopEv, stopping, edt::hal::detail::kClearDtrIoctl, repeat.api());
    CHECK(r2.status == SerialControlStatus::Stuck);
    CHECK_EQ(r2.error, DWORD{ERROR_IO_INCOMPLETE});
    CHECK_EQ(repeat.resetCalls, 0);
    CHECK_EQ(repeat.issueCalls, 0);
    CHECK_EQ(repeat.waitCalls, 0);
    CHECK_EQ(repeat.cancelCalls, 0);
    CHECK_EQ(repeat.collectCalls, 0);
    CHECK_EQ(state.overlapped.Internal, ULONG_PTR{0xCAFEBABE});

    // Repeat call while stopping returns Stopping and STILL makes zero Win32 calls.
    stopping.store(true);
    const auto r3 = edt::hal::detail::runSerialLineControl(
        state, port, fakeHandle(0x4200), stopEv, stopping, edt::hal::detail::kSetRtsIoctl, repeat.api());
    CHECK(r3.status == SerialControlStatus::Stopping);
    CHECK_EQ(r3.error, DWORD{ERROR_IO_INCOMPLETE});
    CHECK_EQ(repeat.resetCalls, 0);
    CHECK_EQ(repeat.issueCalls, 0);
    CHECK(state.stuck.load());
  }

  // 2) Cancel during user stop never completes -> Stopping + stuck=true (so shutdown returns close_timeout).
  {
    SerialControlState state;
    FakeControlDriver drv;
    std::atomic<bool> stopping{false};
    drv.issueOk = false;
    drv.issueError = ERROR_IO_PENDING;
    drv.waitResult = WAIT_OBJECT_0 + 1;
    drv.onWait = [&] { stopping.store(true); };
    drv.cancelWaitResult = WAIT_TIMEOUT;
    const auto r = edt::hal::detail::runSerialLineControl(
        state, port, fakeHandle(0x4201), stopEv, stopping, edt::hal::detail::kSetDtrIoctl, drv.api());
    CHECK(r.status == SerialControlStatus::Stopping);
    CHECK_EQ(r.error, DWORD{ERROR_IO_INCOMPLETE});
    CHECK(!r.timedOut);
    CHECK(state.stuck.load());
    CHECK_EQ(drv.collectCalls, 0);
  }

  // 3) collect() returning ERROR_IO_INCOMPLETE marks stuck (both direct WAIT_OBJECT_0 and post-cancel).
  for (DWORD waitRes : {DWORD{WAIT_OBJECT_0}, DWORD{WAIT_TIMEOUT}}) {
    SerialControlState state;
    FakeControlDriver drv;
    std::atomic<bool> stopping{false};
    drv.issueOk = false;
    drv.issueError = ERROR_IO_PENDING;
    drv.waitResult = waitRes;
    drv.cancelWaitResult = WAIT_OBJECT_0;
    drv.collectOk = false;
    drv.collectError = ERROR_IO_INCOMPLETE;
    const auto r = edt::hal::detail::runSerialLineControl(
        state, port, fakeHandle(0x4202), stopEv, stopping, edt::hal::detail::kSetRtsIoctl, drv.api());
    CHECK(r.status == SerialControlStatus::Stuck);
    CHECK_EQ(r.error, DWORD{ERROR_IO_INCOMPLETE});
    CHECK_EQ(r.timedOut, waitRes == WAIT_TIMEOUT);
    CHECK(state.stuck.load());
  }

  // 4) Late asynchronous completion writes to retained heap OVERLAPPED & signals real event safely,
  //    and state remains permanently stuck even after the late signal arrives.
  {
    struct Retained {
      SerialControlState state;
      HANDLE event = nullptr;
      Retained() : event(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
      ~Retained() {
        if (event) CloseHandle(event);
      }
    };
    auto shared = std::make_shared<Retained>();
    CHECK(shared->event != nullptr);
    std::atomic<bool> stopping{false};
    std::thread lateDriver;
    {
      FakeControlDriver drv;
      drv.issueOk = false;
      drv.issueError = ERROR_IO_PENDING;
      drv.waitResult = WAIT_TIMEOUT;
      drv.cancelWaitResult = WAIT_TIMEOUT;
      drv.onIssue = [&](OVERLAPPED* ov) {
        auto keep = shared;
        lateDriver = std::thread([keep, ov] {
          std::this_thread::sleep_for(std::chrono::milliseconds(30));
          ov->Internal = 0;
          ov->InternalHigh = 0;
          SetEvent(keep->event);
        });
      };
      const auto r = edt::hal::detail::runSerialLineControl(
          shared->state, port, shared->event, stopEv, stopping, edt::hal::detail::kSetDtrIoctl, drv.api());
      CHECK(r.status == SerialControlStatus::Stuck);
      CHECK(shared->state.stuck.load());
    }
    // Wait for the late driver completion after runSerialLineControl and its stack frame returned.
    CHECK_EQ(WaitForSingleObject(shared->event, 2000), DWORD{WAIT_OBJECT_0});
    lateDriver.join();
    CHECK(shared->state.stuck.load());
    // Even after the late completion signalled the event, state must never be reused.
    FakeControlDriver afterLate;
    const auto rAfter = edt::hal::detail::runSerialLineControl(
        shared->state, port, shared->event, stopEv, stopping, edt::hal::detail::kClearDtrIoctl, afterLate.api());
    CHECK(rAfter.status == SerialControlStatus::Stuck);
    CHECK_EQ(afterLate.resetCalls, 0);
    CHECK_EQ(afterLate.issueCalls, 0);
  }
}

EDT_TEST_MAIN()
