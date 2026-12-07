#pragma once
// Native project file dialogs (docs/ARCHITECTURE.md "后端模块": 文件选择用 Windows 原生
// 行为). The engine calls the picks on its project worker thread; each pick runs the
// Common Item Dialog in its own single-threaded COM apartment, owned by a hidden topmost
// window on that thread so the dialog shows above the browser that asked for it.

#include <memory>
#include <optional>
#include <string>

#include "core/engine.h"

namespace edt::app {

class FileDialogPicker final : public engine::PathPicker {
 public:
  FileDialogPicker();
  ~FileDialogPicker() override;
  FileDialogPicker(const FileDialogPicker&) = delete;
  FileDialogPicker& operator=(const FileDialogPicker&) = delete;

  std::optional<std::wstring> pickOpen(const std::wstring& currentPath,
                                       std::string* error) override;
  std::optional<std::wstring> pickSave(const std::wstring& suggestedName,
                                       const std::wstring& currentPath,
                                       std::string* error) override;
  std::optional<std::wstring> pickSaveFile(const std::wstring& title,
                                           const std::wstring& filterLabel,
                                           const std::wstring& filterSpec,
                                           const std::wstring& defaultExt,
                                           const std::wstring& suggestedName,
                                           std::string* error) override;
  // Any thread: closes an open dialog as cancelled; every later pick returns cancelled.
  void cancel() override;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace edt::app
