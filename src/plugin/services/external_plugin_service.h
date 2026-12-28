#pragma once

#include "agent/agent_hooks.h"
#include "base/result.h"
#include "compat/session_types.h"
#include "plugin/plugin_types.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::plugin {

// 桌面宿主暴露给外部插件的统一反向能力桥（由桌面端 UiPluginHost/AppController 注入 ServiceRegistry）
class ExternalPluginHostActions {
public:
  virtual ~ExternalPluginHostActions() = default;

  // ---- 基础导航与文件动作 ----
  virtual Result<void> openSession(std::string_view session_id) = 0;
  virtual Result<void> openFile(std::string_view path_utf8, size_t line) = 0;
  virtual Result<std::string> saveFileWithDialog(std::string_view default_name,
                                                 std::string_view mime_type,
                                                 std::string_view content) = 0;
  virtual void showToast(std::string_view message_utf8,
                         std::string_view tone,
                         std::string_view action_label = {},
                         std::string_view action_plugin_id = {},
                         std::string_view action_id = {},
                         const nlohmann::json& action_payload = nlohmann::json::object()) = 0;

  // ---- host_ui 扩展动作（非阻塞异步原生弹窗与页面导航） ----
  virtual Result<nlohmann::json> showQuickPick(std::string_view owner_plugin_id,
                                               const nlohmann::json& spec,
                                               std::stop_token stop) {
    (void)owner_plugin_id;
    (void)spec;
    (void)stop;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "showQuickPick unavailable");
  }
  virtual Result<nlohmann::json> showFormModal(std::string_view owner_plugin_id,
                                               const nlohmann::json& spec,
                                               std::stop_token stop) {
    (void)owner_plugin_id;
    (void)spec;
    (void)stop;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "showFormModal unavailable");
  }
  virtual Result<nlohmann::json> showConfirm(std::string_view owner_plugin_id,
                                             const nlohmann::json& spec,
                                             std::stop_token stop) {
    (void)owner_plugin_id;
    (void)spec;
    (void)stop;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "showConfirm unavailable");
  }
  virtual Result<void> navigatePage(std::string_view page_id) {
    (void)page_id;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "navigatePage unavailable");
  }
  virtual Result<void> openDockTab(std::string_view kind, std::string_view title_utf8) {
    (void)kind;
    (void)title_utf8;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "openDockTab unavailable");
  }
  virtual Result<void> openOverlay(std::string_view plugin_id, std::string_view overlay_id) {
    (void)plugin_id;
    (void)overlay_id;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "openOverlay unavailable");
  }
  virtual Result<void> openExternal(std::string_view url_utf8) {
    (void)url_utf8;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "openExternal unavailable");
  }

  // ---- host_workspaces 动作 ----
  virtual Result<nlohmann::json> listWorkspaces() {
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "listWorkspaces unavailable");
  }
  virtual Result<nlohmann::json> addWorkspace(std::string_view kind,
                                              std::string_view target_mode_id,
                                              std::string_view target_group_id,
                                              std::stop_token stop) {
    (void)kind;
    (void)target_mode_id;
    (void)target_group_id;
    (void)stop;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "addWorkspace unavailable");
  }
  virtual Result<void> renameWorkspace(std::string_view key_or_id, std::string_view new_name) {
    (void)key_or_id;
    (void)new_name;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "renameWorkspace unavailable");
  }
  virtual Result<void> removeWorkspace(std::string_view key_or_id) {
    (void)key_or_id;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "removeWorkspace unavailable");
  }
  virtual Result<void> reorderWorkspace(std::string_view src_key,
                                        std::string_view dst_key,
                                        bool insert_after) {
    (void)src_key;
    (void)dst_key;
    (void)insert_after;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "reorderWorkspace unavailable");
  }
  virtual Result<void> revealWorkspace(std::string_view path_utf8) {
    (void)path_utf8;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "revealWorkspace unavailable");
  }
  virtual Result<void> openWorkspaceInApp(std::string_view app_id, std::string_view path_utf8) {
    (void)app_id;
    (void)path_utf8;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "openWorkspaceInApp unavailable");
  }
  virtual Result<nlohmann::json> updateWorkspaceEnvironment(const nlohmann::json& params) {
    (void)params;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "updateWorkspaceEnvironment unavailable");
  }
  virtual Result<nlohmann::json> checkWorkspaceResources(const nlohmann::json& params) {
    (void)params;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "checkWorkspaceResources unavailable");
  }

  // ---- host_sessions 动作 ----
  virtual Result<nlohmann::json> listSessions(const nlohmann::json& filter) {
    (void)filter;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "listSessions unavailable");
  }
  virtual Result<nlohmann::json> getActiveSession() {
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "getActiveSession unavailable");
  }
  virtual Result<void> createSessionInWorkspace(std::string_view workspace_path) {
    (void)workspace_path;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "createSessionInWorkspace unavailable");
  }
  virtual Result<void> archiveSession(std::string_view session_id, bool archived) {
    (void)session_id;
    (void)archived;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "archiveSession unavailable");
  }
  virtual Result<void> pinSession(std::string_view session_id, bool pinned) {
    (void)session_id;
    (void)pinned;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "pinSession unavailable");
  }
  virtual Result<void> renameSession(std::string_view session_id, std::string_view new_title) {
    (void)session_id;
    (void)new_title;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "renameSession unavailable");
  }

  // ---- 热启用/握手初始快照查询 ----
  virtual std::optional<nlohmann::json> getHostEventSnapshot(std::string_view topic) {
    (void)topic;
    return std::nullopt;
  }

  // ---- 只读 UI 上下文、设置入口与剪贴板（客户端/Electron 同名能力） ----
  virtual Result<nlohmann::json> getUiContext() {
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "getUiContext unavailable");
  }
  // 宿主真实主题/语言变更事件：仅此时递增 UI 上下文 revision，不在读取时比较快照。
  virtual void notifyUiContextChanged() {}
  virtual Result<void> openSettings() {
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "openSettings unavailable");
  }
  // 按 settings.section id 打开设置；未知或省略的 id 打开默认分区。
  virtual Result<void> openSettingsSection(std::string_view section) {
    (void)section;
    return openSettings();
  }
  virtual Result<std::string> readClipboardText() {
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "readClipboardText unavailable");
  }
  virtual Result<void> writeClipboardText(std::string_view text_utf8) {
    (void)text_utf8;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "writeClipboardText unavailable");
  }
};

// 外部插件统一运行时接口（同时收敛 C++ Native 子进程与内置 QuickJS 沙箱脚本运行时）
class IExternalPluginRuntime {
public:
  virtual ~IExternalPluginRuntime() = default;

  // 供统一 UI 网关转发前端 window.dsh.invoke 调用
  virtual Result<nlohmann::json> invokeUiMethod(std::string_view method,
                                                const nlohmann::json& params,
                                                std::stop_token stop) = 0;

  // 推送宿主主题与语言变化
  virtual void notifyUiContext(bool dark_theme, bool english) = 0;

  // 单向投递原生槽位交互事件（避免嵌套同步等待导致死锁/超时）
  virtual void notifySlotAction(std::string_view slot,
                                std::string_view action,
                                const nlohmann::json& payload) {
    (void)slot;
    (void)action;
    (void)payload;
  }

  // 单向投递宿主状态变更事件（按插件 subscribe_events 过滤）
  virtual void notifyHostEvent(std::string_view topic, const nlohmann::json& payload) {
    (void)topic;
    (void)payload;
  }

  // 推送实时会话事件
  virtual void notifySessionEvent(const std::string& session_id,
                                  const std::string& cwd,
                                  const compat::SessionEvent& ev) {
    (void)session_id;
    (void)cwd;
    (void)ev;
  }

  // 热推送配置变更（返回 true 表示已投递无需重启运行时）
  virtual bool notifyConfigChanged(const nlohmann::json& new_config) {
    (void)new_config;
    return false;
  }

  // 调用外部插件注册的 Agent Hook（带严格超时，由宿主熔断器保护）
  virtual Result<nlohmann::json> invokeHook(std::string_view hook_name,
                                            const nlohmann::json& payload,
                                            std::stop_token stop,
                                            int64_t timeout_ms = 3'000) {
    (void)hook_name;
    (void)payload;
    (void)stop;
    (void)timeout_ms;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "Hook invocation not supported");
  }

  // 调用外部插件注册的动态斜杠命令
  virtual Result<nlohmann::json> invokeCommand(std::string_view command_name,
                                               const nlohmann::json& args_payload,
                                               std::stop_token stop) {
    (void)command_name;
    (void)args_payload;
    (void)stop;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "Dynamic command not supported");
  }

  // Surface Store seat 动作回传（在插件运行时内执行 defineStore 的 action；默认不支持）
  virtual Result<nlohmann::json> dispatchStoreAction(std::string_view seat_id,
                                                     std::string_view action,
                                                     const nlohmann::json& payload,
                                                     std::stop_token stop) {
    (void)seat_id;
    (void)action;
    (void)payload;
    (void)stop;
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED", "Store action dispatch not supported");
  }

  // 获取最近运行诊断日志（stderr 或脚本异常栈，供创造模式排错）
  virtual std::string recentLogs() const { return {}; }

  // 获取本运行时生命周期取消令牌（插件停用或崩溃时自动取消在途请求）
  virtual std::stop_token runtimeStopToken() const { return {}; }

  // 优雅关闭运行时并回收资源
  virtual void shutdown() {}
};

using INativePluginEndpoint = IExternalPluginRuntime;

struct ExternalPluginUiEntry {
  std::string plugin_id;
  std::filesystem::path bundle_dir;
  std::string web_root = "web";
  std::vector<PluginNavPageDecl> nav_pages;
  std::vector<PluginDockTabDecl> dock_tabs;
  std::vector<PluginOverlayDecl> overlays;
  std::vector<PluginActionSlotDecl> composer_actions;
  std::vector<PluginActionSlotDecl> message_actions;
  std::shared_ptr<IExternalPluginRuntime> endpoint;
};

// 线程安全的外部插件 UI 与统一运行时端点注册表（由 PluginManager 创建并共享至 ServiceRegistry）
class ExternalPluginUiRegistry {
public:
  void put(ExternalPluginUiEntry entry) {
    std::scoped_lock lk(mu_);
    const std::string pid = entry.plugin_id;
    if (!entries_.contains(pid)) order_.push_back(pid);
    entries_[pid] = std::move(entry);
  }

  void remove(std::string_view plugin_id) {
    std::scoped_lock lk(mu_);
    const std::string key(plugin_id);
    entries_.erase(key);
    order_.erase(std::remove(order_.begin(), order_.end(), key), order_.end());
  }

  std::vector<ExternalPluginUiEntry> list() const {
    std::scoped_lock lk(mu_);
    std::vector<ExternalPluginUiEntry> out;
    out.reserve(order_.size());
    for (const auto& pid : order_) {
      if (auto it = entries_.find(pid); it != entries_.end()) out.push_back(it->second);
    }
    return out;
  }

  std::optional<ExternalPluginUiEntry> find(std::string_view plugin_id) const {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(std::string(plugin_id));
    if (it == entries_.end()) return std::nullopt;
    return it->second;
  }

  std::optional<ExternalPluginUiEntry> findByNavPage(std::string_view page_id,
                                                     PluginNavPageDecl* out_decl = nullptr) const {
    std::scoped_lock lk(mu_);
    for (const auto& pid : order_) {
      auto it = entries_.find(pid);
      if (it == entries_.end()) continue;
      for (const auto& np : it->second.nav_pages) {
        if (np.page_id == page_id) {
          if (out_decl) *out_decl = np;
          return it->second;
        }
      }
    }
    return std::nullopt;
  }

  std::optional<ExternalPluginUiEntry> findByDockTab(std::string_view kind,
                                                     PluginDockTabDecl* out_decl = nullptr) const {
    std::scoped_lock lk(mu_);
    for (const auto& pid : order_) {
      auto it = entries_.find(pid);
      if (it == entries_.end()) continue;
      for (const auto& dt : it->second.dock_tabs) {
        if (dt.kind == kind) {
          if (out_decl) *out_decl = dt;
          return it->second;
        }
      }
    }
    return std::nullopt;
  }

  std::optional<ExternalPluginUiEntry> findByOverlay(std::string_view plugin_id,
                                                     std::string_view overlay_id,
                                                     PluginOverlayDecl* out_decl = nullptr) const {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(std::string(plugin_id));
    if (it == entries_.end()) return std::nullopt;
    for (const auto& ov : it->second.overlays) {
      if (ov.overlay_id == overlay_id) {
        if (out_decl) *out_decl = ov;
        return it->second;
      }
    }
    return std::nullopt;
  }

  void broadcastUiContext(bool dark_theme, bool english) const {
    std::vector<std::shared_ptr<IExternalPluginRuntime>> eps;
    {
      std::scoped_lock lk(mu_);
      for (const auto& [_, entry] : entries_) {
        if (entry.endpoint) eps.push_back(entry.endpoint);
      }
    }
    for (const auto& ep : eps) ep->notifyUiContext(dark_theme, english);
  }

private:
  mutable std::mutex mu_;
  std::vector<std::string> order_;
  std::unordered_map<std::string, ExternalPluginUiEntry> entries_;
};

// 插件管理受控服务接口（由 PluginManager 注入 ServiceRegistry，供创造模式自省与开发工具使用）
class PluginAdminService {
public:
  virtual ~PluginAdminService() = default;

  virtual std::filesystem::path dshHome() const = 0;
  virtual std::vector<PluginRuntimeInfo> listPlugins() const = 0;
  virtual std::optional<PluginRuntimeInfo> getPluginInfo(std::string_view id) const = 0;
  virtual Result<std::string> installBundleFromDirectory(const std::filesystem::path& src_dir,
                                                         bool enable_immediately) = 0;
  virtual Result<void> setPluginEnabled(std::string_view id, bool enabled) = 0;
  virtual Result<void> restartPlugin(std::string_view id) = 0;
  virtual Result<void> uninstallBundle(std::string_view id, bool purge_data) = 0;
};

}  // namespace dsh::plugin
