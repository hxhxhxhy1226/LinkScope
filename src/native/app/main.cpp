// Program entry (docs/ARCHITECTURE.md "本机服务与安全"): one instance per Windows session,
// the local service on 127.0.0.1, the notification-area icon, and the default browser
// opened with a one-time launch code.
//
// The launch URL carries a credential. It is only handed to ShellExecuteW and then wiped;
// it never appears in a message box, a log or a window title.

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <windowsx.h>

#include <cwchar>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "app/file_dialog.h"
#include "core/auth.h"
#include "core/engine.h"
#include "core/strings.h"
#include "core/update_checker.h"
#include "edt_version.h"
#include "hal/transport.h"
#include "webserver/api_server.h"
#include "webserver/static_files.h"

namespace {

using namespace edt;

constexpr wchar_t kMutexName[] = L"Local\\EmbeddedDebugTerminal-7d0c5a8e-2f4b-4c61-9d3e-8a1b6f2e4c90";
constexpr wchar_t kWindowClass[] = L"EmbeddedDebugTerminal.Host.7d0c5a8e";
constexpr wchar_t kOpenPageMessage[] = L"EmbeddedDebugTerminal.OpenPage.7d0c5a8e";
constexpr UINT kTrayCallback = WM_APP + 1;
constexpr UINT kUpdateChangedMsg = WM_APP + 2;
constexpr UINT kTrayId = 1;
constexpr UINT_PTR kTrayRetryTimer = 1;
constexpr UINT kTrayRetryMs = 2000;
constexpr UINT kMenuOpen = 1;
constexpr UINT kMenuExit = 2;
constexpr UINT kMenuUpdate = 3;
constexpr ULONGLONG kOpenDebounceMs = 1000;  // a double click or a repeated key opens one tab
constexpr ULONGLONG kInstanceWaitMs = 10000;
constexpr ULONGLONG kExitLimitMs = 30000;
constexpr int kIconResource = 1;

struct Host {
  HWND hwnd = nullptr;
  HICON icon = nullptr;
  UINT taskbarCreatedMsg = 0;
  UINT openPageMsg = 0;
  bool iconShown = false;
  bool exiting = false;
  HANDLE exitDone = nullptr;
  ULONGLONG exitDeadline = 0;
  ULONGLONG lastOpenTick = 0;
  int port = 0;
  engine::Engine* engine = nullptr;
  auth::SessionManager* sessions = nullptr;
  server::ApiServer* server = nullptr;
  update::UpdateChecker* updater = nullptr;
};

void showMessage(const wchar_t* text, UINT icon) {
  MessageBoxW(nullptr, text, EDT_PRODUCT_NAME_W, MB_OK | icon | MB_SETFOREGROUND);
}

std::wstring currentExePath() {
  std::vector<wchar_t> buf(MAX_PATH, L'\0');
  for (;;) {
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (n == 0) return {};
    if (n < buf.size() - 1) return std::wstring(buf.data(), n);
    if (buf.size() >= 32768) return {};
    buf.resize(buf.size() * 2, L'\0');
  }
}

std::wstring processExePath(DWORD pid) {
  if (pid == 0) return {};
  const HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!proc) return {};
  std::vector<wchar_t> buf(MAX_PATH, L'\0');
  std::wstring out;
  for (;;) {
    DWORD size = static_cast<DWORD>(buf.size());
    if (QueryFullProcessImageNameW(proc, 0, buf.data(), &size)) {
      out.assign(buf.data(), size);
      break;
    }
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || buf.size() >= 32768) break;
    buf.resize(buf.size() * 2, L'\0');
  }
  CloseHandle(proc);
  return out;
}

// Returns the mutex when this process is the one to run. Otherwise checks whether the
// running instance comes from a different executable path (older/other build): if so,
// offers to close the old instance gracefully and launch this one; otherwise asks the
// running instance to open a new page and returns nullptr.
HANDLE acquireInstance(bool* notified) {
  *notified = false;
  const UINT openMsg = RegisterWindowMessageW(kOpenPageMessage);
  const std::wstring selfPath = currentExePath();
  bool promptedUpgrade = false;
  bool replacingOld = false;
  ULONGLONG deadline = GetTickCount64() + kInstanceWaitMs;
  for (;;) {
    const HANDLE mutex = CreateMutexW(nullptr, FALSE, kMutexName);
    const DWORD err = GetLastError();
    if (mutex && err != ERROR_ALREADY_EXISTS) return mutex;
    if (mutex) CloseHandle(mutex);
    const HWND other = FindWindowW(kWindowClass, EDT_PRODUCT_NAME_W);
    if (other) {
      if (replacingOld) {
        if (GetTickCount64() >= deadline) return nullptr;
        Sleep(100);
        continue;
      }
      DWORD pid = 0;
      GetWindowThreadProcessId(other, &pid);
      const std::wstring otherPath = processExePath(pid);
      if (!promptedUpgrade && !selfPath.empty() && !otherPath.empty() &&
          _wcsicmp(selfPath.c_str(), otherPath.c_str()) != 0) {
        promptedUpgrade = true;
        const std::wstring msg =
            L"检测到另一版本的程序正在后台运行：\n" + otherPath +
            L"\n\n是否退出旧版本并立即启动当前版本（v" + str::widen(EDT_VERSION_STRING) +
            L"）？\n（选择“否”将继续打开旧版本页面）";
        if (MessageBoxW(nullptr, msg.c_str(), EDT_PRODUCT_NAME_W,
                        MB_YESNO | MB_ICONQUESTION | MB_SETFOREGROUND) == IDYES) {
          replacingOld = true;
          PostMessageW(other, WM_CLOSE, 0, 0);
          deadline = GetTickCount64() + kInstanceWaitMs;
          Sleep(150);
          continue;
        }
      }
      if (openMsg) {
        // The user just started this process, so it may pass its right to bring a window
        // to the foreground on to the running instance (and through it to the browser).
        if (pid) AllowSetForegroundWindow(pid);
        if (PostMessageW(other, openMsg, 0, 0)) {
          *notified = true;
          return nullptr;
        }
      }
    }
    if (GetTickCount64() >= deadline) return nullptr;
    Sleep(100);
  }
}

HICON loadSmallIcon(HINSTANCE instance) {
  auto* icon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(kIconResource), IMAGE_ICON,
                                             GetSystemMetrics(SM_CXSMICON),
                                             GetSystemMetrics(SM_CYSMICON), LR_SHARED));
  return icon ? icon : LoadIconW(nullptr, IDI_APPLICATION);
}

bool showTrayIcon(Host* host) {
  NOTIFYICONDATAW nid{};
  nid.cbSize = sizeof(nid);
  nid.hWnd = host->hwnd;
  nid.uID = kTrayId;
  nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
  nid.uCallbackMessage = kTrayCallback;
  nid.hIcon = host->icon;
  std::wstring tip = std::wstring(EDT_PRODUCT_NAME_W) + L" v" + str::widen(EDT_VERSION_STRING);
  if (host->updater) {
    const update::UpdateSnapshot up = host->updater->snapshot();
    if (up.updateAvailable && up.latest) {
      tip += L" (发现新版本 v" + str::widen(up.latest->version) + L")";
    }
  }
  lstrcpynW(nid.szTip, tip.c_str(), ARRAYSIZE(nid.szTip));
  // NIM_ADD fails while the taskbar is not ready yet (the caller retries) and when the
  // icon is still there (e.g. after a taskbar DPI change), in which case it is updated.
  if (!Shell_NotifyIconW(NIM_ADD, &nid) && !Shell_NotifyIconW(NIM_MODIFY, &nid)) return false;
  nid.uVersion = NOTIFYICON_VERSION_4;
  Shell_NotifyIconW(NIM_SETVERSION, &nid);
  host->iconShown = true;
  return true;
}

void hideTrayIcon(Host* host) {
  if (!host->iconShown) return;
  NOTIFYICONDATAW nid{};
  nid.cbSize = sizeof(nid);
  nid.hWnd = host->hwnd;
  nid.uID = kTrayId;
  Shell_NotifyIconW(NIM_DELETE, &nid);
  host->iconShown = false;
}

// Issues a fresh launch code and opens http://127.0.0.1:<port>/#<code> in the default
// browser (docs/API.md "启动与会话").
void openPage(Host* host, bool explicitRequest) {
  if (host->exiting) return;
  const ULONGLONG now = GetTickCount64();
  if (!explicitRequest && host->lastOpenTick != 0 && now - host->lastOpenTick < kOpenDebounceMs)
    return;
  host->lastOpenTick = now;
  std::string code = host->sessions->issueLaunchCode();
  std::wstring url;
  url.reserve(64);
  url.append(L"http://127.0.0.1:").append(std::to_wstring(host->port)).append(L"/#");
  for (const char c : code) url.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
  SecureZeroMemory(&code[0], code.size());
  // Lets the browser come to the front if this process may do so right now (the user
  // clicked the icon, or a second launch passed its right on).
  AllowSetForegroundWindow(ASFW_ANY);
  const auto result = reinterpret_cast<INT_PTR>(
      ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
  SecureZeroMemory(&url[0], url.size() * sizeof(wchar_t));
  if (result <= 32)
    showMessage(L"无法打开默认浏览器，请检查默认浏览器设置后从通知区域重新打开。", MB_ICONWARNING);
}

// Refuses new work, cancels dialogs and pending I/O and closes the channels (event
// streams then end with "shutdown"), stops the service and voids every credential.
void shutdownServices(Host* host) {
  host->engine->shutdown();
  host->server->stop(1000);
  if (host->updater) host->updater->stop(300);
  host->sessions->revokeAll();
}

[[noreturn]] void forceExit() {
  TerminateProcess(GetCurrentProcess(), 1);
  ExitProcess(1);
}

// Keeps this window thread pumping messages until `event` is set, since the shutdown may
// wait for a dialog thread that sends messages here. If the shutdown is still stuck after
// kExitLimitMs (for example in a device driver), the process ends anyway.
void waitPumping(HANDLE event, ULONGLONG deadline) {
  bool quit = false;
  WPARAM quitCode = 0;
  for (;;) {
    const ULONGLONG now = GetTickCount64();
    if (now >= deadline) forceExit();
    const auto remaining = static_cast<DWORD>(deadline - now);
    const DWORD r =
        MsgWaitForMultipleObjectsEx(1, &event, remaining, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    if (r == WAIT_OBJECT_0) break;
    if (r == WAIT_FAILED) {
      if (WaitForSingleObject(event, remaining) != WAIT_OBJECT_0) forceExit();
      break;
    }
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      if (msg.message == WM_QUIT) {
        quit = true;
        quitCode = msg.wParam;
        continue;
      }
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }
  if (quit) PostQuitMessage(static_cast<int>(quitCode));
}

// Runs the exit sequence once and destroys the window, which ends the message loop.
// A close request that arrives while the first one is pumping just waits for it.
void exitApp(Host* host) {
  if (host->exiting) {
    if (host->exitDone) waitPumping(host->exitDone, host->exitDeadline);
    return;
  }
  host->exiting = true;
  host->exitDeadline = GetTickCount64() + kExitLimitMs;
  SetWindowTextW(host->hwnd, L"");  // a new launch no longer finds this instance
  KillTimer(host->hwnd, kTrayRetryTimer);
  hideTrayIcon(host);
  host->exitDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  std::thread worker;
  if (host->exitDone) {
    try {
      worker = std::thread([host] {
        shutdownServices(host);
        SetEvent(host->exitDone);
      });
    } catch (const std::system_error&) {
      // No thread available: shut down on this thread instead.
    }
  }
  if (worker.joinable()) {
    waitPumping(host->exitDone, host->exitDeadline);
    worker.join();
  } else {
    shutdownServices(host);
  }
  DestroyWindow(host->hwnd);
}

void showMenu(Host* host, int x, int y) {
  const HMENU menu = CreatePopupMenu();
  if (!menu) return;
  const update::UpdateSnapshot up =
      host->updater ? host->updater->snapshot() : update::UpdateSnapshot{};
  AppendMenuW(menu, MF_STRING, kMenuOpen, L"打开调试页面");
  if (up.updateAvailable && up.latest) {
    const std::wstring label =
        L"发现新版本 v" + str::widen(up.latest->version) + L" — 前往下载";
    AppendMenuW(menu, MF_STRING, kMenuUpdate, label.c_str());
  } else {
    AppendMenuW(menu, MF_STRING, kMenuUpdate, L"检查更新");
  }
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kMenuExit, L"退出");
  SetMenuDefaultItem(menu, kMenuOpen, FALSE);
  // Without this the menu does not close when the user clicks elsewhere.
  SetForegroundWindow(host->hwnd);
  UINT flags = TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY;
  flags |= GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_RIGHTALIGN : TPM_LEFTALIGN;
  const auto command = static_cast<UINT>(TrackPopupMenuEx(menu, flags, x, y, host->hwnd, nullptr));
  PostMessageW(host->hwnd, WM_NULL, 0, 0);
  DestroyMenu(menu);
  if (command == kMenuOpen) {
    openPage(host, true);
  } else if (command == kMenuUpdate) {
    if (up.updateAvailable && up.latest && update::isAllowedReleaseUrl(up.latest->releaseUrl)) {
      const std::wstring releaseUrl = str::widen(up.latest->releaseUrl);
      AllowSetForegroundWindow(ASFW_ANY);
      ShellExecuteW(nullptr, L"open", releaseUrl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else {
      if (host->updater) host->updater->triggerCheck(true);
      openPage(host, true);
    }
  } else if (command == kMenuExit) {
    exitApp(host);
  }
}

LRESULT CALLBACK hostProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_NCCREATE) {
    auto* created = static_cast<Host*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
    created->hwnd = hwnd;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(created));
    return DefWindowProcW(hwnd, msg, wp, lp);
  }
  auto* host = reinterpret_cast<Host*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (!host) return DefWindowProcW(hwnd, msg, wp, lp);
  if (host->taskbarCreatedMsg != 0 && msg == host->taskbarCreatedMsg) {
    // Explorer restarted (or the taskbar DPI changed): add the icon again.
    host->iconShown = false;
    if (!host->exiting && !showTrayIcon(host)) SetTimer(hwnd, kTrayRetryTimer, kTrayRetryMs, nullptr);
    return 0;
  }
  if (host->openPageMsg != 0 && msg == host->openPageMsg) {  // from a second launch
    openPage(host, false);
    return 0;
  }
  switch (msg) {
    case kTrayCallback:  // NOTIFYICON_VERSION_4: event in LOWORD(lp), anchor point in wp
      switch (LOWORD(lp)) {
        case NIN_SELECT:
        case NIN_KEYSELECT:
          openPage(host, false);
          break;
        case WM_CONTEXTMENU:
          showMenu(host, GET_X_LPARAM(wp), GET_Y_LPARAM(wp));
          break;
        default:
          break;
      }
      return 0;
    case kUpdateChangedMsg:
      if (!host->exiting && host->iconShown) showTrayIcon(host);
      return 0;
    case WM_TIMER:
      if (wp == kTrayRetryTimer && (host->exiting || showTrayIcon(host)))
        KillTimer(hwnd, kTrayRetryTimer);
      return 0;
    case WM_CLOSE:  // e.g. taskkill without /F, an installer or an uninstaller
      exitApp(host);
      return 0;
    case WM_QUERYENDSESSION:
      return TRUE;
    case WM_ENDSESSION:
      if (wp) exitApp(host);
      return 0;
    case WM_DESTROY:
      hideTrayIcon(host);
      PostQuitMessage(0);
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

// Everything after the single-instance check. `*mutex` is released before a startup
// error is shown, so a new launch is not held up by the message box.
int run(HINSTANCE instance, HANDLE* mutex) {
  auto fail = [mutex](const std::wstring& text) {
    if (*mutex) {
      CloseHandle(*mutex);
      *mutex = nullptr;
    }
    showMessage(text.c_str(), MB_ICONERROR);
    return 1;
  };
  if (!hal::initNetworking()) return fail(L"无法初始化网络组件（Winsock）。");
  std::wstring webRoot;
  {
    std::wstring envRoot(32768, L'\0');
    const DWORD n = GetEnvironmentVariableW(L"EDT_WEB_ROOT", envRoot.data(),
                                            static_cast<DWORD>(envRoot.size()));
    if (n > 0 && n < envRoot.size()) {
      envRoot.resize(n);
      webRoot = std::move(envRoot);
    }
  }
  if (!webRoot.empty()) {
    if (GetFileAttributesW((webRoot + L"\\index.html").c_str()) == INVALID_FILE_ATTRIBUTES)
      return fail(L"环境变量 EDT_WEB_ROOT 指向的目录缺少 index.html。");
  } else if (!web::hasEmbeddedAsset("index.html")) {
    webRoot = web::defaultWebRoot();
    if (webRoot.empty() ||
        GetFileAttributesW((webRoot + L"\\index.html").c_str()) == INVALID_FILE_ATTRIBUTES)
      return fail(L"找不到页面文件（web\\index.html），请重新下载完整程序。");
  }

  engine::Options engineOptions;
  engineOptions.picker = std::make_shared<app::FileDialogPicker>();
  engine::Engine engine(std::move(engineOptions));
  auth::SessionManager sessions;
  update::Options updateOptions;
  updateOptions.currentVersion = EDT_VERSION_STRING;
  updateOptions.enableNetwork = true;
  updateOptions.persistPrefs = true;
  auto updater = std::make_shared<update::UpdateChecker>(std::move(updateOptions));
  server::ServerOptions serverOptions;
  serverOptions.webRoot = webRoot;
  serverOptions.updateChecker = updater;
  server::ApiServer server(engine, sessions, serverOptions);
  std::string error;
  const int port = server.start(&error);
  if (port <= 0) return fail(str::widen(error.empty() ? std::string("无法启动本机服务") : error));

  Host host;
  host.port = port;
  host.engine = &engine;
  host.sessions = &sessions;
  host.server = &server;
  host.updater = updater.get();
  host.icon = loadSmallIcon(instance);
  host.taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
  host.openPageMsg = RegisterWindowMessageW(kOpenPageMessage);

  // A hidden top-level window (not message-only, which would miss TaskbarCreated) that
  // owns the icon and that a second launch finds by class and title.
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = hostProc;
  wc.hInstance = instance;
  wc.hIcon = host.icon;
  wc.lpszClassName = kWindowClass;
  if (!RegisterClassExW(&wc) ||
      !CreateWindowExW(WS_EX_TOOLWINDOW, kWindowClass, EDT_PRODUCT_NAME_W, WS_POPUP, 0, 0, 0, 0,
                       nullptr, nullptr, instance, &host)) {
    const DWORD err = GetLastError();
    return fail(L"无法创建程序窗口：" + str::widen(str::systemMessage(err)));
  }
  // Explorer and a second launch may run at a lower integrity level than this process.
  if (host.taskbarCreatedMsg)
    ChangeWindowMessageFilterEx(host.hwnd, host.taskbarCreatedMsg, MSGFLT_ALLOW, nullptr);
  if (host.openPageMsg)
    ChangeWindowMessageFilterEx(host.hwnd, host.openPageMsg, MSGFLT_ALLOW, nullptr);
  ChangeWindowMessageFilterEx(host.hwnd, WM_CLOSE, MSGFLT_ALLOW, nullptr);
  if (!showTrayIcon(&host)) SetTimer(host.hwnd, kTrayRetryTimer, kTrayRetryMs, nullptr);
  openPage(&host, true);
  HWND notifyHwnd = host.hwnd;
  updater->setOnChanged([notifyHwnd](const update::UpdateSnapshot&) {
    if (notifyHwnd) PostMessageW(notifyHwnd, kUpdateChangedMsg, 0, 0);
  });
  updater->startAutoCheck();

  MSG msg;
  int code = 0;
  for (;;) {
    const BOOL got = GetMessageW(&msg, nullptr, 0, 0);
    if (got == 0) {
      code = static_cast<int>(msg.wParam);
      break;
    }
    if (got == -1) break;
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  if (host.exitDone) CloseHandle(host.exitDone);
  updater->setOnChanged(nullptr);
  // On the normal path exitApp has already shut everything down; otherwise the
  // destructors (server, sessions, engine) do it now.
  return code;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
  SetDllDirectoryW(L"");  // keep the working directory out of the DLL search path
  HeapSetInformation(nullptr, HeapEnableTerminationOnCorruption, nullptr, 0);
  // ShellExecuteW and the shell need a single-threaded apartment on this thread.
  const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  bool notified = false;
  HANDLE mutex = acquireInstance(&notified);
  int code = 0;
  if (!mutex) {
    if (!notified) showMessage(L"程序已在运行，但没有响应。请稍后重试。", MB_ICONWARNING);
    code = notified ? 0 : 1;
  } else {
    code = run(instance, &mutex);
    if (mutex) CloseHandle(mutex);
  }
  if (SUCCEEDED(com)) CoUninitialize();
  return code;
}