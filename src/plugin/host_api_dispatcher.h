#pragma once

#include "base/event_bus.h"
#include "plugin/plugin_context.h"
#include "plugin/services/external_plugin_service.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_set>

namespace dsh::plugin {

// 外部插件反向宿主调用与通知的统一鉴权分发器（由 NativePluginClient 与 ScriptPluginRuntime 共享，零重复逻辑）
class HostApiDispatcher {
public:
  struct Context {
    std::string plugin_id;
    std::filesystem::path data_dir;
    std::unordered_set<std::string> capabilities;
    std::shared_ptr<EventBus> bus;
    std::shared_ptr<ServiceRegistry> services;
    std::shared_ptr<agent::SessionManager> session_mgr;
  };

  // 处理来自插件的反向请求（dsh/host/*）；鉴权失败或参数非法时抛出 proto::rpc::JsonRpcErrorException
  static nlohmann::json dispatchRequest(const Context& ctx,
                                        std::string_view method,
                                        const nlohmann::json& params,
                                        std::stop_token stop);

  // 处理来自插件的单向通知（toast / ui_event / contribution_changed）
  static void dispatchNotification(const Context& ctx,
                                   std::string_view method,
                                   const nlohmann::json& params);

  static bool hasCapability(const std::unordered_set<std::string>& caps, std::string_view cap) noexcept {
    return caps.contains(std::string(cap));
  }
};

}  // namespace dsh::plugin
