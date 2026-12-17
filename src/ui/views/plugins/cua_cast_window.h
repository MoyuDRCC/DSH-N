#pragma once

#include "el/ui.h"
#include "plugin/services/cua_service.h"

#include <memory>

namespace dsh::ui {

class AppController;

// 本机 CUA 多窗口 15fps 实时悬浮投屏管理器（最多同时呈现 3 路无边框置顶预览窗，仅 UI 线程调用）
class CuaLocalCastManager {
public:
  explicit CuaLocalCastManager(el::App* app);
  ~CuaLocalCastManager();

  CuaLocalCastManager(const CuaLocalCastManager&) = delete;
  CuaLocalCastManager& operator=(const CuaLocalCastManager&) = delete;

  void setApp(el::App* app);

  // 按 CuaAccessService 的本机活跃窗口目标列表同步多路投屏窗（返回当前是否至少有一路投屏窗处于打开态）
  bool syncWithController(const std::shared_ptr<AppController>& ctrl,
                          const std::shared_ptr<plugin::CuaAccessService>& svc,
                          const plugin::CuaLiveSnapshot& snap);

  // 仅关闭当前全部投屏窗并让后台采集线程进入空闲等待（运行期切换模式/隐藏预览时调用）
  void closeAll();

  // 永久停止并回收 15fps 采集线程、关闭全部投屏窗并解绑 el::App*（应用退出时在插件停机前调用）
  void shutdown();

private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace dsh::ui
