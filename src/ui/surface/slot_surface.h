#pragma once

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
class SlotSurface {
 public:
  explicit SlotSurface(std::shared_ptr<SlotBroker> broker);
  ~SlotSurface();

  SlotSurface(const SlotSurface&) = delete;
  SlotSurface& operator=(const SlotSurface&) = delete;

  const std::shared_ptr<el::ui::WebViewController>& controller() const noexcept { return controller_; }
  std::shared_ptr<SlotBroker> broker() const noexcept { return broker_; }

  // 页面按钮/意图统一回传为 {"type":"dsh.surface.intent","slot",...,"intent","payload"}。
  void setIntentHandler(std::function<void(const nlohmann::json&)> handler);
  void setTheme(std::string_view theme);
  void pushSnapshot();

  const std::string& theme() const noexcept { return theme_; }
  const nlohmann::json& lastIntent() const noexcept { return last_intent_; }

 private:
  void handleMessage(const std::wstring& message);
  void publish(const nlohmann::json& snapshot);
  void post(nlohmann::json message);

  std::shared_ptr<SlotBroker> broker_;
  std::shared_ptr<el::ui::WebViewController> controller_;
  std::function<void(const nlohmann::json&)> intent_handler_;
  uint64_t listener_id_ = 0;
  std::string theme_ = "dark";
  nlohmann::json last_intent_ = nlohmann::json::object();
};

}  // namespace dsh::ui