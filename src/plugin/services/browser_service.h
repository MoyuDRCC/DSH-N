#pragma once

#include "base/result.h"

#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin {

struct DockBrowserTabInfo {
  std::string tab_id;
  std::string url;
  std::string title;
  bool active = false;
  bool loading = false;
  bool can_go_back = false;
  bool can_go_forward = false;
};

struct DockBrowserNavResult {
  std::string tab_id;
  std::string url;
  std::string title;
  bool newly_opened = false;
};

// 右侧工作台内置 WebView2 浏览器桥接服务（由桌面宿主 UiPluginHost 注册，按会话严格隔离）
class DockBrowserBridgeService {
public:
  virtual ~DockBrowserBridgeService() = default;

  // 列出指定会话归属的所有右侧浏览器标签页
  virtual Result<std::vector<DockBrowserTabInfo>> listTabs(std::string_view session_id,
                                                           std::stop_token stop = {}) = 0;

  // 确保指定会话拥有可用浏览器页签（缺省 tab_id 复用活跃页签或新建），仅在当前活跃会话首次打开时按配置展开右侧栏
  virtual Result<DockBrowserTabInfo> ensureTab(std::string_view session_id,
                                               std::string_view tab_id,
                                               bool create_new,
                                               bool auto_open_dock,
                                               std::stop_token stop) = 0;

  // 在指定会话的浏览器页签导航并等待页面加载完成
  virtual Result<DockBrowserNavResult> navigate(std::string_view session_id,
                                                std::string_view tab_id,
                                                std::string_view url,
                                                bool auto_open_dock,
                                                int64_t timeout_ms,
                                                std::stop_token stop) = 0;

  // 选中 / 后退 / 前进 / 刷新 / 关闭指定会话的浏览器页签
  virtual Result<DockBrowserTabInfo> selectTab(std::string_view session_id,
                                               std::string_view tab_id,
                                               std::stop_token stop = {}) = 0;
  virtual Result<DockBrowserNavResult> goBack(std::string_view session_id,
                                              std::string_view tab_id,
                                              int64_t timeout_ms,
                                              std::stop_token stop) = 0;
  virtual Result<DockBrowserNavResult> goForward(std::string_view session_id,
                                                 std::string_view tab_id,
                                                 int64_t timeout_ms,
                                                 std::stop_token stop) = 0;
  virtual Result<DockBrowserNavResult> reload(std::string_view session_id,
                                              std::string_view tab_id,
                                              int64_t timeout_ms,
                                              std::stop_token stop) = 0;
  virtual Result<void> closeTab(std::string_view session_id,
                                std::string_view tab_id,
                                std::stop_token stop = {}) = 0;

  // 释放已销毁会话归属的全部浏览器实例
  virtual void disposeSession(std::string_view session_id) = 0;

  // 在目标浏览器页签执行 JS 表达式并返回 JSON 字符串结果
  virtual Result<std::string> evalJs(std::string_view session_id,
                                     std::string_view tab_id,
                                     std::string_view script,
                                     int64_t timeout_ms,
                                     std::stop_token stop) = 0;

  // 直接调用目标 WebView2 实例的 Chrome DevTools Protocol (CDP) 方法
  virtual Result<std::string> callCdp(std::string_view session_id,
                                      std::string_view tab_id,
                                      std::string_view method,
                                      std::string_view params_json,
                                      int64_t timeout_ms,
                                      std::stop_token stop) = 0;
};

}  // namespace dsh::plugin
