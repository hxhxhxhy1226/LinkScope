// Development server, never shipped (EXCLUDE_FROM_ALL): runs the engine and the local
// service in a console and prints the launch URL there, so the page can be opened in any
// browser, including an automated test browser. The program itself only ever hands the
// URL to the default browser.
//
//   edt_dev_server [--web-root <dir>] [--project-file <file>]
//
//   --web-root      page directory (default: %EDT_WEB_ROOT%, else <exe dir>\web)
//   --project-file  loading and "save as" use this file instead of the file dialogs
//
// Enter prints a new launch URL (one is also printed every 45 s); "q" + Enter or Ctrl+C
// exits. At the end of a redirected stdin the server keeps running.

#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "app/file_dialog.h"
#include "core/auth.h"
#include "core/engine.h"
#include "core/strings.h"
#include "hal/transport.h"
#include "webserver/api_server.h"
#include "webserver/static_files.h"

namespace {

using namespace edt;

std::mutex gMu;
std::condition_variable gCv;
bool gStop = false;

void requestStop() {
  {
    std::lock_guard<std::mutex> lock(gMu);
    gStop = true;
  }
  gCv.notify_all();
}

BOOL WINAPI onConsoleCtrl(DWORD) {
  requestStop();
  return TRUE;
}

// Stands in for the file dialogs so page checks can load and save without a person.
class FixedPicker final : public engine::PathPicker {
 public:
  explicit FixedPicker(std::wstring path) : path_(std::move(path)) {}
  std::optional<std::wstring> pickOpen(const std::wstring&, std::string* error) override {
    if (error) error->clear();
    return path_;
  }
  std::optional<std::wstring> pickSave(const std::wstring&, const std::wstring&,
                                       std::string* error) override {
    if (error) error->clear();
    return path_;
  }
  void cancel() override {}

 private:
  std::wstring path_;
};

void printLaunchUrl(auth::SessionManager& sessions, int port) {
  const std::string code = sessions.issueLaunchCode();
  std::printf("启动地址（60 秒内有效）: http://127.0.0.1:%d/#%s\n", port, code.c_str());
  std::fflush(stdout);
}

std::wstring envVar(const wchar_t* name) {
  std::wstring value(32768, L'\0');
  const DWORD n = GetEnvironmentVariableW(name, &value[0], static_cast<DWORD>(value.size()));
  if (n == 0 || n >= value.size()) return std::wstring();
  value.resize(n);
  return value;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  SetConsoleOutputCP(CP_UTF8);
  std::wstring webRoot;
  std::wstring projectFile;
  for (int i = 1; i < argc; ++i) {
    const std::wstring arg = argv[i];
    if (arg == L"--web-root" && i + 1 < argc) {
      webRoot = argv[++i];
    } else if (arg == L"--project-file" && i + 1 < argc) {
      projectFile = argv[++i];
    } else {
      std::fprintf(stderr, "用法: edt_dev_server [--web-root <目录>] [--project-file <文件>]\n");
      return 2;
    }
  }
  if (webRoot.empty()) webRoot = envVar(L"EDT_WEB_ROOT");
  if (webRoot.empty()) {
    const std::wstring candidate = web::defaultWebRoot();
    if (!candidate.empty() &&
        GetFileAttributesW((candidate + L"\\index.html").c_str()) != INVALID_FILE_ATTRIBUTES) {
      webRoot = candidate;
    }
  }
  if (!hal::initNetworking()) {
    std::fprintf(stderr, "无法初始化网络组件（Winsock）\n");
    return 1;
  }

  engine::Options options;
  if (projectFile.empty()) {
    options.picker = std::make_shared<app::FileDialogPicker>();
  } else {
    options.picker = std::make_shared<FixedPicker>(projectFile);
  }
  engine::Engine engine(std::move(options));
  auth::SessionManager sessions;
  server::ServerOptions serverOptions;
  serverOptions.webRoot = webRoot;
  server::ApiServer server(engine, sessions, serverOptions);
  std::string error;
  const int port = server.start(&error);
  if (port <= 0) {
    std::fprintf(stderr, "%s\n", error.c_str());
    return 1;
  }
  SetConsoleCtrlHandler(onConsoleCtrl, TRUE);
  std::printf("开发服务器已启动: http://127.0.0.1:%d/  页面来源: %s\n", port,
              webRoot.empty() ? "<内置压缩资源>" : str::narrow(webRoot).c_str());
  if (!projectFile.empty()) std::printf("工程文件: %s\n", str::narrow(projectFile).c_str());
  std::printf("回车: 新的启动地址；q 回车或 Ctrl+C: 退出\n");
  printLaunchUrl(sessions, port);

  // getline cannot be interrupted, so the reader is detached; ExitProcess below ends it.
  std::thread([&sessions, port] {
    std::string line;
    while (std::getline(std::cin, line)) {
      if (line == "q") {
        requestStop();
        return;
      }
      printLaunchUrl(sessions, port);
    }
  }).detach();

  {
    std::unique_lock<std::mutex> lock(gMu);
    while (!gCv.wait_for(lock, std::chrono::seconds(45), [] { return gStop; })) {
      lock.unlock();
      printLaunchUrl(sessions, port);
      lock.lock();
    }
  }
  std::printf("正在退出…\n");
  std::fflush(stdout);
  engine.shutdown();
  server.stop(1000);
  sessions.revokeAll();
  std::printf("已退出\n");
  std::fflush(stdout);
  // Ends the detached reader too, before the objects it uses are destroyed.
  ExitProcess(0);
}