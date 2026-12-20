#pragma once

#include "el/ui.h"

#include <memory>

namespace dsh::ui {

class AppController;

// Computer Use 实时投屏窗口控制器（仅在 UI 线程调用）
class CuaPipController {
public:
  explicit CuaPipController(el::App* app);
  ~CuaPipController();

  void setApp(el::App* app);

  // 根据 CuaAccessService 实时状态同步多窗口投屏
  void syncWithController(const std::shared_ptr<AppController>& ctrl);

  // 关闭投屏窗口并停止预览帧流
  void closeWindow();

  // 应用退出期永久回收投屏窗口、本机投屏后台线程并解绑 el::App*
  void shutdown();

private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace dsh::ui
