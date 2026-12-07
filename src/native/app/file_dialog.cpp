#include "app/file_dialog.h"

#include <windows.h>
#include <objbase.h>
#include <shobjidl.h>

#include <atomic>
#include <mutex>

#include "core/strings.h"

namespace edt::app {
namespace {

constexpr UINT_PTR kPollTimer = 1;
constexpr UINT kPollMs = 100;
constexpr wchar_t kOwnerClass[] = L"EmbeddedDebugTerminal.DialogOwner.7d0c5a8e";

// Releases a COM interface at scope exit.
template <typename T>
class ComRef {
 public:
  ComRef() = default;
  ~ComRef() {
    if (p_) p_->Release();
  }
  ComRef(const ComRef&) = delete;
  ComRef& operator=(const ComRef&) = delete;
  T* get() const { return p_; }
  T* operator->() const { return p_; }
  T** put() { return &p_; }
  void** out() { return reinterpret_cast<void**>(&p_); }

 private:
  T* p_ = nullptr;
};

// Lives on the picking thread's stack while its dialog is shown.
struct OwnerState {
  IFileDialog* dialog;
  const std::atomic<bool>* cancelled;
};

// IFileDialog::Close has to run on the dialog's own thread, so a timer on the owner
// window (delivered by the dialog's modal loop) polls the cancel flag. Close is ignored
// while the dialog is still being created, so it is repeated until Show returns.
LRESULT CALLBACK ownerProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_TIMER && wp == kPollTimer) {
    auto* state = reinterpret_cast<OwnerState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (state && state->cancelled->load()) state->dialog->Close(HRESULT_FROM_WIN32(ERROR_CANCELLED));
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

// A hidden, topmost tool window owns the dialog: the dialog then stays above the
// browser that asked for it, centred on the monitor under the mouse pointer.
HWND createOwner(OwnerState* state) {
  static std::once_flag once;
  static ATOM atom = 0;
  std::call_once(once, [] {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ownerProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kOwnerClass;
    atom = RegisterClassExW(&wc);
  });
  if (!atom) return nullptr;
  POINT pt{};
  GetCursorPos(&pt);
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  int x = 0;
  int y = 0;
  if (GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY), &mi)) {
    x = mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left) / 2;
    y = mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top) / 2;
  }
  const HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kOwnerClass, L"", WS_POPUP,
                                    x, y, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!hwnd) return nullptr;
  SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
  if (!SetTimer(hwnd, kPollTimer, kPollMs, nullptr)) {
    DestroyWindow(hwnd);
    return nullptr;
  }
  return hwnd;
}

// The folder of `path` if it still exists, else empty (the dialog then starts in the
// folder it used last).
std::wstring existingFolderOf(const std::wstring& path) {
  const size_t slash = path.find_last_of(L"\\/");
  if (slash == std::wstring::npos || slash == 0) return std::wstring();
  std::wstring folder = path.substr(0, slash);
  if (folder.size() == 2 && folder[1] == L':') folder += L'\\';
  const DWORD attrs = GetFileAttributesW(folder.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) return std::wstring();
  return folder;
}

std::string dialogError(HRESULT hr) {
  const unsigned long code = HRESULT_FACILITY(hr) == FACILITY_WIN32
                                 ? static_cast<unsigned long>(HRESULT_CODE(hr))
                                 : static_cast<unsigned long>(hr);
  return "无法显示文件对话框：" + str::systemMessage(code);
}

// Shows one dialog. Returns the chosen path; nullopt with *failure == S_OK when the user
// or cancel() closed it, nullopt with a failing *failure when it could not be shown.
std::optional<std::wstring> showDialog(bool save, const std::wstring& title,
                                       const std::wstring& filterLabel,
                                       const std::wstring& filterSpec,
                                       const std::wstring& defaultExt,
                                       const std::wstring& suggestedName,
                                       const std::wstring& currentPath,
                                       const std::atomic<bool>& cancelled, HRESULT* failure) {
  ComRef<IFileDialog> dlg;
  HRESULT hr = CoCreateInstance(save ? CLSID_FileSaveDialog : CLSID_FileOpenDialog, nullptr,
                                CLSCTX_INPROC_SERVER, IID_IFileDialog, dlg.out());
  if (FAILED(hr)) {
    *failure = hr;
    return std::nullopt;
  }
  FILEOPENDIALOGOPTIONS options = 0;
  if (SUCCEEDED(dlg->GetOptions(&options))) {
    options |= FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR;
    options |= save ? FOS_OVERWRITEPROMPT : FOS_FILEMUSTEXIST;
    dlg->SetOptions(options);
  }
  const COMDLG_FILTERSPEC types[] = {{filterLabel.c_str(), filterSpec.c_str()},
                                     {L"所有文件 (*.*)", L"*.*"}};
  dlg->SetFileTypes(2, types);
  dlg->SetFileTypeIndex(1);
  dlg->SetTitle(title.c_str());
  if (save) {
    if (!defaultExt.empty()) dlg->SetDefaultExtension(defaultExt.c_str());
    if (!suggestedName.empty()) dlg->SetFileName(suggestedName.c_str());
  }
  const std::wstring folder = existingFolderOf(currentPath);
  if (!folder.empty()) {
    ComRef<IShellItem> item;
    if (SUCCEEDED(SHCreateItemFromParsingName(folder.c_str(), nullptr, IID_IShellItem, item.out())))
      dlg->SetFolder(item.get());
  }

  OwnerState state{dlg.get(), &cancelled};
  const HWND owner = createOwner(&state);
  if (!owner) {
    const DWORD err = GetLastError();
    *failure = HRESULT_FROM_WIN32(err ? err : ERROR_INVALID_WINDOW_HANDLE);
    return std::nullopt;
  }
  hr = cancelled.load() ? HRESULT_FROM_WIN32(ERROR_CANCELLED) : dlg->Show(owner);
  KillTimer(owner, kPollTimer);
  SetWindowLongPtrW(owner, GWLP_USERDATA, 0);
  DestroyWindow(owner);
  if (cancelled.load() || hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return std::nullopt;
  if (FAILED(hr)) {
    *failure = hr;
    return std::nullopt;
  }
  ComRef<IShellItem> result;
  hr = dlg->GetResult(result.put());
  PWSTR raw = nullptr;
  if (SUCCEEDED(hr)) hr = result->GetDisplayName(SIGDN_FILESYSPATH, &raw);
  if (FAILED(hr) || !raw) {
    if (raw) CoTaskMemFree(raw);
    *failure = FAILED(hr) ? hr : E_FAIL;
    return std::nullopt;
  }
  std::wstring path(raw);
  CoTaskMemFree(raw);
  return path;
}

// Each pick runs in its own single-threaded apartment on the calling thread.
std::optional<std::wstring> runPick(bool save, const std::wstring& title,
                                    const std::wstring& filterLabel,
                                    const std::wstring& filterSpec,
                                    const std::wstring& defaultExt,
                                    const std::wstring& suggestedName,
                                    const std::wstring& currentPath,
                                    const std::atomic<bool>& cancelled, std::string* error) {
  if (error) error->clear();
  if (cancelled.load()) return std::nullopt;
  const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  if (FAILED(init)) {
    if (error) *error = dialogError(init);
    return std::nullopt;
  }
  HRESULT failure = S_OK;
  std::optional<std::wstring> path = showDialog(save, title, filterLabel, filterSpec, defaultExt,
                                                suggestedName, currentPath, cancelled, &failure);
  CoUninitialize();
  if (FAILED(failure) && error) *error = dialogError(failure);
  return path;
}

}  // namespace

struct FileDialogPicker::Impl {
  std::atomic<bool> cancelled{false};
};

FileDialogPicker::FileDialogPicker() : impl_(std::make_unique<Impl>()) {}
FileDialogPicker::~FileDialogPicker() = default;

std::optional<std::wstring> FileDialogPicker::pickOpen(const std::wstring& currentPath,
                                                       std::string* error) {
  return runPick(false, L"加载工程", L"工程文件 (*.json)", L"*.json", L"json", std::wstring(),
                 currentPath, impl_->cancelled, error);
}

std::optional<std::wstring> FileDialogPicker::pickSave(const std::wstring& suggestedName,
                                                       const std::wstring& currentPath,
                                                       std::string* error) {
  return runPick(true, L"保存工程", L"工程文件 (*.json)", L"*.json", L"json", suggestedName,
                 currentPath, impl_->cancelled, error);
}

std::optional<std::wstring> FileDialogPicker::pickSaveFile(const std::wstring& title,
                                                           const std::wstring& filterLabel,
                                                           const std::wstring& filterSpec,
                                                           const std::wstring& defaultExt,
                                                           const std::wstring& suggestedName,
                                                           std::string* error) {
  return runPick(true, title, filterLabel, filterSpec, defaultExt, suggestedName, std::wstring(),
                 impl_->cancelled, error);
}

void FileDialogPicker::cancel() { impl_->cancelled.store(true); }

}  // namespace edt::app
