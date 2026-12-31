#pragma once

#include "base/event_bus.h"
#include "base/result.h"
#include "base/thread_pool.h"
#include "plugin/services/external_plugin_service.h"
#include "ui/theme/dsh_theme.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace dsh::ui {

// 桌面端唯一内置插件 UI 网关：
// - 严格绑定 127.0.0.1:0（随机空闲端口），按需启动；
// - 短生命周期 HTTP/RPC 走有界工作池并透传插件/网关 stop_token 取消传播；
// - 长生命周期 SSE 流由单一 WSAPoll/poll 多路复用线程统一托管，零线程池饥饿；
// - 自动注入 /__dsh/theme.css 与 window.dsh 前端桥。
class PluginUiGateway {
public:
  PluginUiGateway(std::shared_ptr<plugin::ExternalPluginUiRegistry> registry,
                  std::shared_ptr<EventBus> bus);
  ~PluginUiGateway();

  PluginUiGateway(const PluginUiGateway&) = delete;
  PluginUiGateway& operator=(const PluginUiGateway&) = delete;

  // 按需启动监听与 SSE 复用线程，幂等返回本地基础地址（如 http://127.0.0.1:54321）
  Result<std::string> ensureStarted();
  void stop();

  // 更新当前宿主主题与语言快照并通知全部在线 SSE 客户端刷新样式
  void updateUiContext(const DshPalette& pal, bool dark_theme, std::string_view language);

  // 生成指定外部插件页面的访问 URL
  std::string pageUrl(std::string_view plugin_id, std::string_view entry_rel) const;

  uint16_t port() const noexcept { return port_.load(std::memory_order_acquire); }

private:
  struct SseClient {
    std::string plugin_id;
    uintptr_t sock = ~uintptr_t{0};
    std::mutex write_mu;
    std::atomic<bool> closed{false};
  };

  void acceptLoop();
  void sseMonitorLoop();
  void handleConnection(uintptr_t client_sock);
  std::string buildThemeCssLocked() const;
  std::string buildBridgeJs(std::string_view plugin_id) const;
  void pushSseEvent(std::string_view plugin_id_filter,
                    std::string_view topic,
                    const nlohmann::json& payload);

  std::shared_ptr<plugin::ExternalPluginUiRegistry> registry_;
  std::shared_ptr<EventBus> bus_;
  Subscription ui_event_sub_;

  std::mutex start_mu_;
  uintptr_t listen_sock_ = ~uintptr_t{0};
  std::atomic<uint16_t> port_{0};
  std::atomic<bool> running_{false};
  std::stop_source gateway_stop_;
  std::string nonce_;
  std::unique_ptr<ThreadPool> http_pool_;
  std::thread accept_thread_;
  std::thread sse_poll_thread_;

  mutable std::mutex ctx_mu_;
  DshPalette pal_ = dshPalette(false);
  bool dark_theme_ = false;
  std::string language_ = "zh";

  std::mutex sse_mu_;
  std::vector<std::shared_ptr<SseClient>> sse_clients_;

#if defined(_WIN32)
  bool wsa_ready_ = false;
#endif
};

}  // namespace dsh::ui
