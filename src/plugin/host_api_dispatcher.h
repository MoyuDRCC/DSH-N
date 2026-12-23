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

  // ---- rc.4 SlotCore 等价的动态槽位注册（均要求 ui_contributions 能力，只允许操作本插件自己的注册项） ----
  // 语义对齐 packages/client/ui-slots/src/client/index.ts 的 SlotCore.register / entriesOfSlot：
  // list/keyed 必填 id/key；冲突与遮蔽按全局表判定（任一插件占用同 cell 同 priority 即抛错），
  // 不同 priority 可遮蔽（升序低者渲染，跨插件同样生效）；
  // list 条目按 (priority, order, 注册顺序) 排序，keyed 按 (priority, 注册顺序) 排序，cell 键含槽位名；
  // 注销幂等，只会移除本插件注册的条目；胜出者变更时同组受影响的其他插件会被重投影。
  static nlohmann::json registerSlot(const Context& ctx, const nlohmann::json& options);
  static nlohmann::json unregisterSlot(const Context& ctx, uint64_t registration_id);
  // Store seat：把插件脚本 defineStore 的新状态写回宿主并重新投影到条目字段（见 script_plugin_runtime.cpp）
  static nlohmann::json syncSlotStore(const Context& ctx, uint64_t seat_id, const nlohmann::json& state);
  // 自省当前插件的动态注册项
  static nlohmann::json listSlots(const Context& ctx);
  // 原生槽位声明目录（DSH-N 声明的可注入座位及其 rc.4 别名/键类型/作用域）；不要求声明条目存在
  static nlohmann::json listDeclaredSlots();
  // 全部 React Slot Surface 槽位声明（SurfaceReact 组），供创造模式 / dshn_plugin_inspect 列出可注册的 React 槽位。
  static nlohmann::json listSurfaceReactSlots();
  // React Slot Surface 的全局条目表（surface.plugin.page 等声明座位的全部候选，按 priority/order/seq 排序）
  static nlohmann::json surfaceSlotEntries();
  // dsh.slots.inject 的声明探测：原生槽位启动即声明，未知键保持等待
  static bool isSlotDeclared(std::string_view raw_name) noexcept;
  // 插件停用、失败或脚本运行时关闭时回收该插件的全部动态注册并重投影同组其余插件（被它遮蔽的条目恢复）；
  // 该插件自己在 UiContributionStore 的家族由 PluginManager::removePlugin（或 Bundle 清理回调）清空
  static void clearSlotsForPlugin(std::string_view plugin_id);
};

}  // namespace dsh::plugin
