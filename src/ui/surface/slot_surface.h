#pragma once

#include "el/core/composer.h"
#include "el/widgets/webview.h"
#include "ui/surface/slot_broker.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace dsh::ui {

// 独立 WebView2 React Surface 宿主：
// - 页面来自离线预打包的 res/surface/surface.html（React 19.3.1 + jsx-runtime 内联）；
// - 原生只推送可序列化 JSON 快照，Surface 页面用 React 渲染条目；
// - 页面通过受控消息桥回传 ready / intent，不向主 UI DOM 注入第三方脚本。
//
// 线程契约：
// - 构造、析构、controller() 访问与 NativeWebView 挂载/卸载必须在 UI 线程；
// - WebView2 的 onReady/onMessage 回调由 WebView2 在 UI 线程触发，内部再按需并入 UI 投递队列；
// - broker 变更通知可来自任意线程：SlotSurface 只暂存最新快照，通过 bindUiThread/bindToCurrentWindow
//   绑定的 el::WindowPostToken 用 el::postToWindow 投递到 UI 线程后才调用 WebViewController::postMessage；
// - 未绑定 UI 通道时，若通知来自 UI 线程则直接发送；来自其他线程则保留最新 pending，待下次 UI 侧
//   bind/pushSnapshot 时补发（绝不在工作线程直接访问 WebView2）；
// - 异步回调只持有 std::weak_ptr<Core> 或 std::shared_ptr<Core> 存活令牌，不捕获 SlotSurface this；
//   析构先标记 Core 失效、摘 broker 监听，再清 WebView2 回调，已复制在途的回调安全空转。
class SlotSurface {
 public:
  explicit SlotSurface(std::shared_ptr<SlotBroker> broker);
  ~SlotSurface();

  SlotSurface(const SlotSurface&) = delete;
  SlotSurface& operator=(const SlotSurface&) = delete;

  const std::shared_ptr<el::ui::WebViewController>& controller() const noexcept;
  std::shared_ptr<SlotBroker> broker() const noexcept;

  // 绑定窗口 UI 投递通道；应在 UI 线程调用。绑定后 broker 可从任意线程变更。
  void bindUiThread(el::WindowPostToken token);
  // 捕获当前 compose 的窗口 WindowPostToken；在视图根闭包内每帧调用即可自动绑定，非 compose 环境为空操作。
  void bindToCurrentWindow();

  // 页面按钮/意图统一回传为 {"type":"dsh.surface.intent","slot",...,"intent","payload"}。
  // handler 在 UI 线程执行；可在任意线程调用 setIntentHandler（内部加锁）。
  void setIntentHandler(std::function<void(const nlohmann::json&)> handler);
  // 主题与快照发送同样经 UI 投递；未绑定通道时须在 UI 线程调用。
  void setTheme(std::string_view theme);
  // 插件组件模块所在的 Gateway 基地址（如 http://127.0.0.1:54321）；快照会带上它供 Surface 安装共享模块 import map。
  void setModuleBase(std::string_view base_url);
  // 独立槽位视图：只渲染指定槽位（空串 = 渲染全部槽位），如设置页的 settings.section。
  void setView(std::string_view slot_key);
  void pushSnapshot();

  const std::string& theme() const noexcept;
  const nlohmann::json& lastIntent() const noexcept;

 private:
  struct Core;
  std::shared_ptr<Core> core_;
  uint64_t listener_id_ = 0;
};

}  // namespace dsh::ui
