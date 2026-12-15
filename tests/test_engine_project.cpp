// Engine project-load/save integration (docs/API.md section 11). A controlled
// PathPicker replaces Windows interaction; the injected transport never opens
// sockets or devices. Files live only in a unique workspace build-agents directory.
// These tests exercise asynchronous commit boundaries, not native-dialog UX or
// physical-device acceptance. Every worker/barrier wait is bounded.
#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/clock.h"
#include "core/engine.h"
#include "core/json.h"
#include "project/project_file.h"
#include "testing.h"

using namespace edt;

namespace {
namespace fs = std::filesystem;

struct WorkspaceFiles {
  fs::path directory;
  std::vector<fs::path> files;

  WorkspaceFiles() {
    wchar_t tmpEnv[32768];
    const DWORD tmpCount = GetEnvironmentVariableW(L"EDT_TEST_TMP_DIR", tmpEnv, 32768);
    fs::path parent;
    if (tmpCount > 0 && tmpCount < 32768) {
      parent = fs::path(std::wstring(tmpEnv, tmpCount));
    } else {
      parent = fs::temp_directory_path() / "edt-test-tmp";
    }
    fs::create_directories(parent);
    parent = fs::weakly_canonical(parent);
    directory = parent / ("test-engine-project-" + std::to_string(GetCurrentProcessId())
                           + "-" + std::to_string(clock::monotonicUs()));
    CHECK(fs::create_directory(directory));
    CHECK_EQ(fs::weakly_canonical(directory).parent_path(), parent);
  }

  ~WorkspaceFiles() {
    // Remove only the named files created by this fixture, then the empty directory.
    // No recursive deletion, no user-supplied path and no fallback to another tree.
    std::error_code ignored;
    for (const fs::path& file : files) fs::remove(file, ignored);
    fs::remove(directory, ignored);
  }

  std::wstring path(const char* name) {
    const fs::path file = directory / name;
    CHECK_EQ(file.parent_path(), directory);
    files.push_back(file);
    return file.wstring();
  }
};

void writeText(const std::wstring& path, const std::string& text) {
  std::ofstream file(fs::path(path), std::ios::binary | std::ios::trunc);
  CHECK(file.good());
  file.write(text.data(), static_cast<std::streamsize>(text.size()));
  file.flush();
  CHECK(file.good());
}

Json readDocument(const std::wstring& path) {
  project::Project document;
  const auto error = project::loadProjectFile(path, document);
  CHECK(!error.has_value());
  return project::toJson(document);
}

// One plan is armed before each API request. Holding a pick creates a deterministic
// window in which another API call can change the project or channel state.
class ControlledPicker final : public engine::PathPicker {
 public:
  void plan(std::optional<std::wstring> path, bool hold = false) {
    std::lock_guard<std::mutex> lock(mu_);
    path_ = std::move(path);
    entered_ = false;
    released_ = !hold;
  }

  void awaitEntered() {
    std::unique_lock<std::mutex> lock(mu_);
    CHECK(cv_.wait_for(lock, std::chrono::seconds(2), [this] { return entered_; }));
  }

  void release() {
    std::lock_guard<std::mutex> lock(mu_);
    released_ = true;
    cv_.notify_all();
  }

  int calls() {
    std::lock_guard<std::mutex> lock(mu_);
    return calls_;
  }

  std::optional<std::wstring> pickOpen(const std::wstring&, std::string* error) override {
    return pick(error);
  }

  std::optional<std::wstring> pickSave(const std::wstring&, const std::wstring&,
                                     std::string* error) override {
    return pick(error);
  }

  void cancel() override {
    std::lock_guard<std::mutex> lock(mu_);
    cancelled_ = true;
    cv_.notify_all();
  }

 private:
  std::optional<std::wstring> pick(std::string* error) {
    std::unique_lock<std::mutex> lock(mu_);
    ++calls_;
    entered_ = true;
    cv_.notify_all();
    if (!cv_.wait_for(lock, std::chrono::seconds(5), [this] { return released_ || cancelled_; })) {
      *error = "测试文件选择等待超时";
      return std::nullopt;
    }
    return cancelled_ ? std::nullopt : path_;
  }

  std::mutex mu_;
  std::condition_variable cv_;
  std::optional<std::wstring> path_;
  bool entered_ = false;
  bool released_ = true;
  bool cancelled_ = false;
  int calls_ = 0;
};

struct Wire {
  std::mutex mu;
  std::condition_variable cv;
  std::deque<std::vector<uint8_t>> pending;
  bool stopping = false;
  size_t delivered = 0;

  void receive(std::vector<uint8_t> data) {
    std::unique_lock<std::mutex> lock(mu);
    const size_t target = delivered + pending.size() + 1;
    pending.push_back(std::move(data));
    cv.notify_all();
    CHECK(cv.wait_for(lock, std::chrono::seconds(2), [&] { return delivered >= target; }));
  }
};

class CountingTransport final : public hal::Transport {
 public:
  explicit CountingTransport(std::shared_ptr<Wire> wire) : wire_(std::move(wire)) {}
  ~CountingTransport() override { shutdown(1000); }

  std::optional<hal::Error> open(const std::atomic<bool>& cancel, hal::Endpoint&) override {
    if (cancel) return hal::Error{"cancelled", "已取消"};
    std::lock_guard<std::mutex> lock(wire_->mu);
    wire_->stopping = false;
    return std::nullopt;
  }

  void start(hal::Sink* sink) override {
    reader_ = std::thread([wire = wire_, sink] {
      std::unique_lock<std::mutex> lock(wire->mu);
      for (;;) {
        wire->cv.wait(lock, [&] { return wire->stopping || !wire->pending.empty(); });
        if (wire->stopping) return;
        auto data = std::move(wire->pending.front());
        wire->pending.pop_front();
        lock.unlock();
        sink->onReceive(hal::RxInfo{}, data.data(), data.size(), clock::monotonicUs());
        lock.lock();
        ++wire->delivered;
        wire->cv.notify_all();
      }
    });
  }

  hal::WriteResult write(uint64_t, const uint8_t*, size_t len) override {
    hal::WriteResult result;
    result.bytesWritten = len;
    return result;
  }

  void requestStop() override {
    std::lock_guard<std::mutex> lock(wire_->mu);
    wire_->stopping = true;
    wire_->cv.notify_all();
  }

  bool shutdown(int) override {
    requestStop();
    if (reader_.joinable()) reader_.join();
    return true;
  }

 private:
  std::shared_ptr<Wire> wire_;
  std::thread reader_;
};

engine::Options options(const std::shared_ptr<ControlledPicker>& picker,
                        const std::shared_ptr<Wire>& wire) {
  engine::Options result;
  result.opWaitMs = 0;
  result.picker = picker;
  result.transportFactory = [wire](const project::Channel&, std::atomic<uint64_t>*) {
    return std::make_unique<CountingTransport>(wire);
  };
  return result;
}

Json awaitOperation(engine::Engine& eng, const ApiResult& initial) {
  CHECK(initial.status == 200 || initial.status == 202);
  Json operation = initial.body.at("operation");
  const int64_t deadline = clock::monotonicUs() + 3000000;
  while (operation.at("state") == "queued" || operation.at("state") == "running") {
    if (clock::monotonicUs() >= deadline) FAIL("operation did not reach a terminal state");
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    const ApiResult fetched = eng.getOperation(operation.at("id").get<std::string>());
    CHECK_EQ(fetched.status, 200);
    operation = fetched.body.at("operation");
  }
  return operation;
}

std::vector<Json> eventsSince(engine::Engine& eng, uint64_t cursor) {
  std::string text;
  CHECK(eng.hub().read(cursor, UINT64_MAX, SIZE_MAX, text) == events::EventHub::Cursor::Ok);
  std::vector<Json> events;
  size_t position = 0;
  while ((position = text.find("\ndata: ", position)) != std::string::npos) {
    const size_t end = text.find("\n\n", position);
    CHECK(end != std::string::npos);
    events.push_back(Json::parse(text.substr(position + 7, end - position - 7)));
    position = end;
  }
  return events;
}

// Compare reusable configuration, runtime counters/states, file identity and save
// baseline, excluding the operation history and wall-clock/event cursor fields.
Json retainedState(engine::Engine& eng) {
  const Json snap = eng.snapshot(0);
  return Json{{"project", snap.at("project")}, {"channels", snap.at("channels")},
              {"projectGeneration", snap.at("projectGeneration")},
              {"projectRevision", snap.at("projectRevision")},
              {"savedRevision", snap.at("savedRevision")}, {"dirty", snap.at("dirty")},
              {"projectFile", snap.at("projectFile")}};
}

struct Fixture {
  WorkspaceFiles files;
  std::shared_ptr<ControlledPicker> picker = std::make_shared<ControlledPicker>();
  std::shared_ptr<Wire> wire = std::make_shared<Wire>();
  engine::Engine eng{options(picker, wire)};
  std::string channelId;

  Fixture() {
    const ApiResult added = eng.createChannel(Json{{"displayName", "测试数据通道"},
        {"type", "tcpClient"}, {"settings", {{"host", "127.0.0.1"}, {"port", 502},
                                            {"connectTimeoutMs", 1000}}},
        {"expectedRevision", revision()}});
    CHECK_EQ(added.status, 201);
    CHECK_EQ(eng.snapshot(0).at("projectGeneration"), Json("0"));
    channelId = added.body.at("channel").at("id").get<std::string>();
    rename("基线工程");
  }

  std::string revision() { return eng.snapshot(0).at("projectRevision").get<std::string>(); }

  void rename(const char* name) {
    const Json generation = eng.snapshot(0).at("projectGeneration");
    const ApiResult changed = eng.updateSettings(Json{{"expectedRevision", revision()},
                                                     {"projectName", name}});
    CHECK_EQ(changed.status, 200);
    CHECK_EQ(eng.snapshot(0).at("projectGeneration"), generation);
  }

  Json save(const std::wstring& path) {
    const Json generation = eng.snapshot(0).at("projectGeneration");
    picker->plan(path);
    const Json operation = awaitOperation(eng, eng.saveProject(Json{{"expectedRevision", revision()}, {"saveAs", true}}));
    CHECK_EQ(eng.snapshot(0).at("projectGeneration"), generation);
    return operation;
  }

  ApiResult heldLoad(const std::wstring& path) {
    picker->plan(path, true);
    const ApiResult result = eng.loadProject(Json{{"expectedRevision", revision()}});
    CHECK_EQ(result.status, 202);
    picker->awaitEntered();
    return result;
  }

  void open() {
    CHECK_EQ(awaitOperation(eng, eng.openChannel(channelId)).at("state"), Json("succeeded"));
  }

  void close() {
    CHECK_EQ(awaitOperation(eng, eng.closeChannel(channelId)).at("state"), Json("succeeded"));
  }

  void traffic() {
    open();
    wire->receive({0x00, 0xFF, 0x41});
    const Json sent = awaitOperation(eng, eng.send(channelId, Json{{"encoding", "hex"}, {"data", "00 FF"}}));
    CHECK_EQ(sent.at("state"), Json("succeeded"));
    CHECK_EQ(sent.at("bytesWritten"), Json(2));
    close();
  }

  std::wstring savedBaseline(const char* name = "baseline.json") {
    const std::wstring path = files.path(name);
    CHECK_EQ(save(path).at("state"), Json("succeeded"));
    return path;
  }
};

}  // namespace

EDT_TEST(engine_project_save_load_restores_config_once_and_resets_capture_counters) {
  Fixture f;
  f.traffic();
  const Json captured = f.eng.snapshot(0).at("channels").at(0).at("counters");
  CHECK_EQ(captured.at("rxBytes"), Json("3"));
  CHECK_EQ(captured.at("txBytes"), Json("2"));
  const std::string savedRevision = f.revision();
  const uint64_t saveCursor = f.eng.hub().lastEventId();
  const std::wstring path = f.savedBaseline();
  const Json savedDocument = readDocument(path);
  CHECK_EQ(f.revision(), savedRevision);  // saving/traffic are not config changes
  CHECK_EQ(f.eng.snapshot(0).at("channels").at(0).at("counters"), captured);
  CHECK_EQ(f.eng.snapshot(0).at("savedRevision"), Json(savedRevision));
  int savedEvents = 0;
  for (const Json& event : eventsSince(f.eng, saveCursor)) {
    if (event.at("type") == "project.saved") ++savedEvents;
    CHECK(event.at("type") != "project.updated");
  }
  CHECK_EQ(savedEvents, 1);
  const int pickerCalls = f.picker->calls();
  const Json directSave = awaitOperation(f.eng, f.eng.saveProject(Json{{"expectedRevision", f.revision()}, {"saveAs", false}}));
  CHECK_EQ(directSave.at("state"), Json("succeeded"));
  CHECK_EQ(f.eng.snapshot(0).at("projectGeneration"), Json("0"));
  CHECK_EQ(f.picker->calls(), pickerCalls);  // existing file bypasses the picker

  f.rename("尚未保存的新名字");
  const std::string beforeLoad = f.revision();
  const uint64_t loadCursor = f.eng.hub().lastEventId();
  f.picker->plan(path);
  const Json loaded = awaitOperation(f.eng, f.eng.loadProject(Json{{"expectedRevision", beforeLoad}}));
  CHECK_EQ(loaded.at("state"), Json("succeeded"));
  const Json snap = f.eng.snapshot(0);
  CHECK_EQ(snap.at("project"), savedDocument);
  CHECK(!savedDocument.contains("projectGeneration"));  // runtime metadata never changes schema v1
  CHECK_EQ(snap.at("projectGeneration"), Json("1"));
  CHECK_EQ(snap.at("projectRevision"), Json(std::to_string(std::stoull(beforeLoad) + 1)));
  CHECK_EQ(snap.at("savedRevision"), snap.at("projectRevision"));
  CHECK_EQ(snap.at("dirty"), Json(false));
  CHECK_EQ(snap.at("channels").at(0).at("state"), Json("stopped"));
  const Json zero = {{"rxBytes", "0"}, {"txBytes", "0"}, {"rxEvents", "0"}, {"txEvents", "0"}};
  CHECK_EQ(snap.at("channels").at(0).at("counters"), zero);
  int loadedEvents = 0;
  for (const Json& event : eventsSince(f.eng, loadCursor))
    if (event.at("type") == "project.updated") {
      ++loadedEvents;
      CHECK_EQ(event.at("cause"), Json("load"));
      CHECK_EQ(event.at("projectGeneration"), Json("1"));
    }
  CHECK_EQ(loadedEvents, 1);

  // Loading the same saved project again must still be distinguishable after an
  // event-stream gap. Project identity stays the same; the runtime generation changes.
  const Json projectId = snap.at("project").at("projectId");
  f.picker->plan(path);
  CHECK_EQ(awaitOperation(f.eng, f.eng.loadProject(Json{{"expectedRevision", f.revision()}})).at("state"),
           Json("succeeded"));
  CHECK_EQ(f.eng.snapshot(0).at("project").at("projectId"), projectId);
  CHECK_EQ(f.eng.snapshot(0).at("projectGeneration"), Json("2"));
  CHECK_EQ(f.save(path).at("state"), Json("succeeded"));
  CHECK_EQ(f.eng.snapshot(0).at("projectGeneration"), Json("2"));
}

EDT_TEST(engine_project_cancel_load_or_save_preserves_document_file_and_counters) {
  Fixture f;
  f.traffic();
  const std::wstring path = f.savedBaseline();
  f.rename("未保存的更改");
  const Json before = retainedState(f.eng);
  const Json diskBefore = readDocument(path);
  for (bool save : {false, true}) {
    f.picker->plan(std::nullopt);
    const Json operation = awaitOperation(f.eng, save
        ? f.eng.saveProject(Json{{"expectedRevision", f.revision()}, {"saveAs", true}})
        : f.eng.loadProject(Json{{"expectedRevision", f.revision()}}));
    CHECK_EQ(operation.at("state"), Json("cancelled"));
    CHECK_EQ(retainedState(f.eng), before);
    CHECK_EQ(readDocument(path), diskBefore);
  }
}

EDT_TEST(engine_project_invalid_files_fail_without_partial_configuration_commit) {
  Fixture f;
  f.savedBaseline();
  const Json before = retainedState(f.eng);
  const std::wstring invalidJson = f.files.path("invalid-json.json");
  const std::wstring invalidModel = f.files.path("invalid-model.json");
  writeText(invalidJson, "{\"schemaVersion\":1,\"channels\":[");
  Json document = before.at("project");
  document.at("channels").at(0).at("settings").at("port") = 0;
  writeText(invalidModel, document.dump());
  const std::pair<std::wstring, const char*> cases[] = {
      {invalidJson, "invalid_json"}, {invalidModel, "invalid_project"}};
  for (const auto& entry : cases) {
    f.picker->plan(entry.first);
    const Json operation = awaitOperation(f.eng, f.eng.loadProject(Json{{"expectedRevision", f.revision()}}));
    CHECK_EQ(operation.at("state"), Json("failed"));
    CHECK_EQ(operation.at("error").at("code"), Json(entry.second));
    if (std::string(entry.second) == "invalid_project")
      CHECK_EQ(operation.at("error").at("field"), Json("channels[0].settings.port"));
    CHECK_EQ(retainedState(f.eng), before);
  }
}

EDT_TEST(engine_project_busy_rejects_second_file_operations_without_queueing_them) {
  Fixture f;
  const std::wstring path = f.savedBaseline();
  const ApiResult held = f.heldLoad(path);
  const int calls = f.picker->calls();
  const Json before = retainedState(f.eng);
  const ApiResult secondLoad = f.eng.loadProject(Json{{"expectedRevision", f.revision()}});
  const ApiResult secondSave = f.eng.saveProject(Json{{"expectedRevision", f.revision()}, {"saveAs", true}});
  for (const ApiResult& rejected : {secondLoad, secondSave}) {
    CHECK_EQ(rejected.status, 409);
    CHECK_EQ(rejected.body.at("error").at("code"), Json("busy"));
  }
  CHECK_EQ(f.picker->calls(), calls);
  CHECK_EQ(f.eng.snapshot(0).at("operations").size(), size_t{1});
  CHECK_EQ(retainedState(f.eng), before);
  f.picker->release();
  CHECK_EQ(awaitOperation(f.eng, held).at("state"), Json("succeeded"));
}

EDT_TEST(engine_project_load_rechecks_revision_after_picker_and_preserves_newer_changes) {
  Fixture f;
  const std::wstring path = f.savedBaseline();
  const ApiResult held = f.heldLoad(path);
  f.rename("另一个页面提交的新名字");
  const Json newer = retainedState(f.eng);
  f.picker->release();
  const Json operation = awaitOperation(f.eng, held);
  CHECK_EQ(operation.at("state"), Json("failed"));
  CHECK_EQ(operation.at("error").at("code"), Json("revision_conflict"));
  CHECK_EQ(retainedState(f.eng), newer);
}

EDT_TEST(engine_project_load_checks_channel_state_both_before_picker_and_before_commit) {
  Fixture f;
  const std::wstring path = f.savedBaseline();
  f.open();
  const int calls = f.picker->calls();
  const ApiResult rejected = f.eng.loadProject(Json{{"expectedRevision", f.revision()}});
  CHECK_EQ(rejected.status, 409);
  CHECK_EQ(rejected.body.at("error").at("code"), Json("invalid_state"));
  CHECK_EQ(f.picker->calls(), calls);
  f.close();

  const ApiResult held = f.heldLoad(path);
  const std::string beforeOpen = f.revision();
  f.open();
  CHECK_EQ(f.revision(), beforeOpen);  // the state conflict is independent of revision
  const Json running = retainedState(f.eng);
  f.picker->release();
  const Json operation = awaitOperation(f.eng, held);
  CHECK_EQ(operation.at("state"), Json("failed"));
  CHECK_EQ(operation.at("error").at("code"), Json("invalid_state"));
  CHECK_EQ(retainedState(f.eng), running);  // no replaced project or lost running resource
  f.close();
}

EDT_TEST(engine_project_save_writes_accepted_snapshot_and_keeps_later_changes_dirty) {
  Fixture f;
  const std::wstring originalPath = f.savedBaseline();
  f.rename("被受理的保存版本");
  const Json accepted = f.eng.snapshot(0);
  const std::wstring nextPath = f.files.path("new-save.json");
  f.picker->plan(nextPath, true);
  const ApiResult held = f.eng.saveProject(Json{{"expectedRevision", f.revision()}, {"saveAs", true}});
  CHECK_EQ(held.status, 202);
  f.picker->awaitEntered();
  f.rename("保存期间新增的更改");
  const Json latestDocument = f.eng.snapshot(0).at("project");
  const std::string latestRevision = f.revision();
  f.picker->release();
  const Json operation = awaitOperation(f.eng, held);
  CHECK_EQ(operation.at("state"), Json("succeeded"));
  CHECK_EQ(readDocument(nextPath), accepted.at("project"));
  CHECK_EQ(readDocument(originalPath).at("projectName"), Json("基线工程"));
  const Json snap = f.eng.snapshot(0);
  CHECK_EQ(snap.at("project"), latestDocument);
  CHECK_EQ(snap.at("projectRevision"), Json(latestRevision));
  CHECK_EQ(snap.at("savedRevision"), accepted.at("projectRevision"));
  CHECK_EQ(operation.at("result").at("savedRevision"), accepted.at("projectRevision"));
  CHECK_EQ(snap.at("dirty"), Json(true));
  CHECK_EQ(snap.at("projectFile").at("name"), Json("new-save.json"));
}

EDT_TEST(engine_project_failed_save_retains_previous_file_save_baseline_and_changes) {
  Fixture f;
  const std::wstring path = f.savedBaseline();
  const Json diskBefore = readDocument(path);
  f.rename("必须保留的未保存更改");
  const Json before = retainedState(f.eng);
  // The parent is deliberately absent inside this fixture's own workspace directory.
  const std::wstring missingParent = (f.files.directory / "absent" / "new.json").wstring();
  f.picker->plan(missingParent);
  const Json operation = awaitOperation(f.eng, f.eng.saveProject(Json{{"expectedRevision", f.revision()}, {"saveAs", true}}));
  CHECK_EQ(operation.at("state"), Json("failed"));
  CHECK_EQ(operation.at("error").at("code"), Json("io_error"));
  CHECK_EQ(retainedState(f.eng), before);
  CHECK_EQ(readDocument(path), diskBefore);
  CHECK(!fs::exists(fs::path(missingParent)));
}

EDT_TEST_MAIN()
