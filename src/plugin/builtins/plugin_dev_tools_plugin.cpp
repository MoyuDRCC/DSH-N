#include "plugin/builtins/builtin_registrars.h"

#include "agent/tool.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "plugin/bundle_plugin.h"
#include "plugin/host_api_dispatcher.h"
#include "plugin/services/external_plugin_service.h"

#include <filesystem>
#include <unordered_set>

namespace dsh::plugin {

namespace {

const char* stateToString(PluginState st) noexcept {
  switch (st) {
    case PluginState::Disabled: return "disabled";
    case PluginState::Active: return "active";
    case PluginState::Failed: return "failed";
    case PluginState::BlockedByDependency: return "blocked_by_dependency";
  }
  return "unknown";
}

const std::unordered_set<std::string>& knownCapabilities() {
  static const std::unordered_set<std::string> kCaps = {
      "mcp_tools",      "ui_rpc",          "ui_contributions", "host_ui",
      "host_workspaces","host_sessions",   "storage_kv",       "agent_hooks",
      "commands_dynamic","session_events", "host_navigation",  "host_save_file",
  };
  return kCaps;
}

const std::unordered_set<std::string>& knownHooks() {
  static const std::unordered_set<std::string> kHooks = {
      "*",
      "session.bootstrap", "session_bootstrap",
      "step.prepare",      "before_step",
      "tool.pre_execute",  "before_tool",
      "tool.post_execute", "after_tool",
      "turn.stopping",     "turn_stopping",
  };
  return kHooks;
}

// 校验外部插件目录的 plugin.json、运行入口、前端静态页与能力/钩子声明
nlohmann::json validateBundleDirectory(const std::filesystem::path& dir,
                                       const std::shared_ptr<PluginAdminService>& admin) {
  nlohmann::json errors = nlohmann::json::array();
  nlohmann::json warnings = nlohmann::json::array();
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec)) {
    errors.push_back("Directory does not exist: " + utf::wideToUtf8(dir.wstring()));
    return {{"valid", false}, {"errors", std::move(errors)}, {"warnings", std::move(warnings)}};
  }

  auto loaded = loadBundleFromDirectory(dir);
  if (!loaded) {
    errors.push_back(loaded.error().code + ": " + loaded.error().message);
    return {{"valid", false}, {"errors", std::move(errors)}, {"warnings", std::move(warnings)}};
  }

  const auto& m = loaded.value().manifest;
  if (admin) {
    if (auto existing = admin->getPluginInfo(m.id);
        existing.has_value() && existing->manifest.source == PluginSource::Builtin) {
      errors.push_back("Plugin id conflicts with a builtin plugin: " + m.id);
    }
  }

  const std::string& rtype = m.runtime.type;
  if (!rtype.empty() && rtype != "script" && rtype != "native" && rtype != "command") {
    errors.push_back("Unsupported runtime.type: " + rtype);
  }
  if (rtype == "script") {
    const std::string entry = m.runtime.entry.empty() ? "index.js" : m.runtime.entry;
    if (!std::filesystem::is_regular_file(dir / utf::utf8ToWide(entry), ec)) {
      errors.push_back("Missing script entry file: " + entry);
    }
  } else if (rtype == "native") {
    const std::string plat = currentPlatformKey();
    auto bit = m.runtime.binaries.find(plat);
    if (bit == m.runtime.binaries.end()) {
      errors.push_back("runtime.binaries missing current platform: " + plat);
    } else if (!std::filesystem::is_regular_file(dir / utf::utf8ToWide(bit->second), ec)) {
      errors.push_back("Declared native binary not found: " + bit->second);
    }
  }

  const std::filesystem::path web_root = dir / utf::utf8ToWide(m.ui_web_root.empty() ? "web" : m.ui_web_root);
  for (const auto& np : m.nav_pages) {
    if (!std::filesystem::is_regular_file(web_root / utf::utf8ToWide(np.entry), ec)) {
      errors.push_back("nav_page '" + np.page_id + "' missing web entry: " + np.entry);
    }
  }
  for (const auto& dt : m.dock_tabs) {
    if (!std::filesystem::is_regular_file(web_root / utf::utf8ToWide(dt.entry), ec)) {
      errors.push_back("dock_tab '" + dt.kind + "' missing web entry: " + dt.entry);
    }
  }
  for (const auto& ov : m.overlays) {
    if (!std::filesystem::is_regular_file(web_root / utf::utf8ToWide(ov.entry), ec)) {
      errors.push_back("overlay '" + ov.overlay_id + "' missing web entry: " + ov.entry);
    }
  }

  for (const auto& cap : m.runtime.capabilities) {
    if (!knownCapabilities().contains(cap)) {
      warnings.push_back("Unknown capability: " + cap);
    }
  }
  for (const auto& hk : m.runtime.hooks) {
    if (!knownHooks().contains(hk)) {
      warnings.push_back("Unknown agent hook: " + hk);
    }
  }
  if (!m.runtime.hooks.empty() &&
      std::find(m.runtime.capabilities.begin(), m.runtime.capabilities.end(), "agent_hooks") ==
          m.runtime.capabilities.end()) {
    warnings.push_back("runtime.hooks declared without 'agent_hooks' in runtime.capabilities");
  }

  return {
      {"valid", errors.empty()},
      {"pluginId", m.id},
      {"version", m.version},
      {"runtimeType", rtype.empty() ? "declarative" : rtype},
      {"errors", std::move(errors)},
      {"warnings", std::move(warnings)},
  };
}

// 只读自省工具：向创造模式 Agent 返回当前版本完整插件契约与实时已装插件状态
class PluginInspectTool final : public agent::ITool {
public:
  explicit PluginInspectTool(std::shared_ptr<ServiceRegistry> services) : services_(std::move(services)) {}

  llm::ToolSchema schema() const override {
    return {
        "dshn_plugin_inspect",
        "Inspect DSH-N plugin runtime contract (capabilities, Host APIs, native UI slots, Agent hooks, theme CSS vars) "
        "and installed plugin states.",
        nlohmann::json::parse(R"({
          "type": "object",
          "properties": {
            "plugin_id": {
              "type": "string",
              "description": "Optional plugin ID to inspect detailed runtime state and recent logs."
            }
          }
        })"),
    };
  }

  bool isMutating() const noexcept override { return false; }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext&) override {
    auto admin = services_ ? services_->get<PluginAdminService>() : nullptr;
    auto ui_reg = services_ ? services_->get<ExternalPluginUiRegistry>() : nullptr;

    const std::string target_id =
        (args.is_object() && args.contains("plugin_id") && args["plugin_id"].is_string())
            ? args["plugin_id"].get<std::string>()
            : std::string{};

    const std::filesystem::path dsh_home = admin ? admin->dshHome() : std::filesystem::path{};
    const std::filesystem::path native_dir = dsh_home.empty() ? std::filesystem::path{} : compat::nativeDataDir(dsh_home);

    nlohmann::json installed = nlohmann::json::array();
    if (admin) {
      for (const auto& info : admin->listPlugins()) {
        if (!target_id.empty() && info.manifest.id != target_id) continue;
        nlohmann::json item = {
            {"id", info.manifest.id},
            {"name", info.manifest.name_zh},
            {"nameEn", info.manifest.name_en},
            {"version", info.manifest.version},
            {"source", info.manifest.source == PluginSource::Builtin ? "builtin" : "bundle"},
            {"runtimeType", info.manifest.runtime.type.empty() ? "declarative" : info.manifest.runtime.type},
            {"state", stateToString(info.state)},
            {"enabledIntent", info.enabled_intent},
            {"lastError", info.last_error},
        };
        if (!target_id.empty() && ui_reg) {
          if (auto ui = ui_reg->find(target_id); ui.has_value() && ui->endpoint) {
            std::string logs = ui->endpoint->recentLogs();
            if (logs.size() > 8192) logs = logs.substr(logs.size() - 8192);
            item["recentLogs"] = std::move(logs);
          }
        }
        installed.push_back(std::move(item));
      }
    }

    nlohmann::json out = {
        {"platform", currentPlatformKey()},
        {"paths",
         {{"dshHome", utf::wideToUtf8(dsh_home.generic_wstring())},
          {"pluginsDir", utf::wideToUtf8((dsh_home / "plugins").generic_wstring())},
          {"pluginDataRoot", utf::wideToUtf8((native_dir / "plugin-data").generic_wstring())},
          {"nativeDataDir", utf::wideToUtf8(native_dir.generic_wstring())}}},
        {"runtimeTypes", nlohmann::json::array({"script", "native", "command", "declarative"})},
        {"capabilities",
         {{"mcp_tools", "Register MCP tools into ToolRegistry (mcp__<plugin_id>__<name>)"},
          {"ui_rpc", "Handle window.dsh.invoke() RPC from WebView pages"},
          {"ui_contributions", "Push native UI slot snapshots via notifications/dsh/contribution_changed or dsh.slots.contribute; register React components into the Slot Surface via dsh.slots.register({ name: 'surface.plugin.page', id, order, priority, props, locale }, 'panel.js') where the second argument is an ESM module path relative to ui.web_root and imports shared react / react-dom / react/jsx-runtime"},
          {"host_ui", "Show native QuickPick/FormModal/Confirm/Toast, navigate pages, open dock tabs/overlays/files/URLs, read theme/locale, open settings, read/write clipboard text"},
          {"host_workspaces", "List/add/rename/remove/reorder/reveal workspaces, open workspace in app, update environment resources, check resources, and read-only workspaceFiles list/stat/read/search; JS helpers dsh.host.updateWorkspaceEnvironment/checkWorkspaceResources/insideInstallationDirectory"},
          {"host_sessions", "List/getActive/open/create/archive/pin/rename sessions, emit plugin session events and session.search"},
          {"storage_kv", "Atomic per-plugin KV JSON store under $DSH_HOME/dsh-native/plugin-data/<id>/kv.json"},
          {"agent_hooks", "Bridge KV-cache safe Agent lifecycle hooks (3s timeout, 3-fail circuit breaker)"},
          {"commands_dynamic", "Register dynamic /slash commands handled by runtime"},
          {"session_events", "Receive real-time SessionEvent stream filtered by runtime.subscribe_events"}}},
        {"hostApiMethods",
         {{"storage_kv", {"dsh/host/kv_get", "dsh/host/kv_set", "dsh/host/kv_delete", "dsh/host/kv_keys"}},
          {"host_ui",
           {"dsh/host/ui/show_quick_pick", "dsh/host/ui/show_form_modal", "dsh/host/ui/show_confirm",
            "dsh/host/ui/navigate_page", "dsh/host/ui/open_dock_tab", "dsh/host/ui/open_overlay",
            "dsh/host/ui/open_external", "dsh/host/ui/get_theme", "dsh/host/ui/get_locale",
            "dsh/host/ui/open_settings", "dsh/host/settings/open", "dsh/host/clipboard/read_text", "dsh/host/clipboard/write_text",
            "dsh/host/open_file", "dsh/host/save_file"}},
          {"host_workspaces",
           {"dsh/host/list_workspaces", "dsh/host/add_workspace", "dsh/host/rename_workspace",
            "dsh/host/remove_workspace", "dsh/host/reorder_workspace", "dsh/host/reveal_workspace",
            "dsh/host/update_workspace_environment", "dsh/host/check_workspace_resources",
            "dsh/host/open_workspace_in_app", "dsh/host/workspace_files/scopeOf",
            "dsh/host/workspace_files/list", "dsh/host/workspace_files/stat",
            "dsh/host/workspace_files/read", "dsh/host/workspace_files/readBytes",
            "dsh/host/workspace_files/search"}},
          {"host_sessions",
           {"dsh/host/list_sessions", "dsh/host/get_active_session", "dsh/host/open_session",
            "dsh/host/create_session", "dsh/host/archive_session", "dsh/host/pin_session",
            "dsh/host/rename_session", "dsh/host/emit_plugin_event", "dsh/host/get_session_events",
            "dsh/host/get_host_event_snapshot", "dsh/host/session/search"}},
          {"ui_slots_dynamic",
           {"dsh/host/slots/register", "dsh/host/slots/unregister", "dsh/host/slots/store_sync",
            "dsh/host/slots/list", "dsh/host/slots/declarations"}},
          {"notifications",
           {"notifications/dsh/contribution_changed", "notifications/dsh/ui_event", "notifications/dsh/toast"}}}},
        {"hostApiReturnShapes",
         {{"dsh.host.kvGet(key)", "{ found: boolean, value: any | null }"},
          {"dsh.host.kvSet(key, value)", "{ ok: true }"},
          {"dsh.host.kvKeys()", "{ keys: string[] }"},
          {"dsh.host.listSessions(filter)", "{ sessions: [{ id, title, cwd, workspaceKey, running, pinned, archived, unread, failed, preset }], activeSessionId }"},
          {"dsh.host.getActiveSession()", "{ sessionId, title, cwd, workspaceKey, preset, running }"},
          {"dsh.host.openSession(sessionId)", "{ ok: true }"},
          {"dsh.host.listWorkspaces()", "{ workspaces: [{ id, path, pathKey, name, isRemote, sessionCount, activeCount, runningCount, ... }], workspaceSnapshotReady, activeWorkspacePath, activeWorkspaceKey }"},
          {"dsh.host.updateWorkspaceEnvironment(params)", "{ ok: true, environmentId, environment: { id, resources: [{ kind, path }], createdAt, updatedAt, workspaceId }, resources: [{ kind, path }] } (params={ environmentId | workspaceId/workspaceKey, resources, acceptInstallationDirectory? }; an unaccepted new directory inside the installation directory rejects with Error code='workspace/installation-directory' and details.path)"},
          {"dsh.host.checkWorkspaceResources(params)", "{ ok: true, items: [{ path, local, available }], unavailable: string[], insideInstallationDirectory: string[] } (insideInstallationDirectory keeps the originally requested paths; empty when no installation directory is configured)"},
          {"dsh.host.insideInstallationDirectory(path)", "boolean (calls checkWorkspaceResources with [{ kind: 'dir', path }] and matches the original path exactly)"},
          {"dsh.host.call(method, params) rejection", "Error { message, code: string, details?: any } (JSON-RPC error.data={code, details?{path}}; details is omitted without a path; code is '' and details undefined when error.data is absent)"},
          {"dsh.host.showQuickPick(spec)", "{ cancelled: boolean, selectedId?: string, actionId?: string }"},
          {"dsh.host.showFormModal(spec)", "{ cancelled: boolean, values?: Record<string, any> }"},
          {"dsh.host.showConfirm(spec)", "{ cancelled: boolean, confirmed: boolean }"},
          {"dsh.host.getSessionEvents(sessionId, { afterSeq?, limit? })", "{ sessionId, events: SessionEvent[], hasMore: boolean }"},
          {"dsh.host.getHostEventSnapshot(topic)", "{ found: boolean, topic, snapshot?: any }"},
          {"dsh.host.listDeclaredSlots()", "{ slots: [{ name, rc4Alias, keyed, scope }] }"},
          {"dsh.host.getTheme()", "{ preference, active: { id, colorScheme }, revision }"},
          {"dsh.host.getLocale()", "{ active, locales: [{ id }], revision }"},
          {"dsh.host.openSettings(section?)", "{ ok: true } (无参=General；支持 account/models/presets/ssh/general 或 settings.section id；未知 id 拒绝并返回 code=settings/section-not-found，页面不变)"},
          {"dsh.host.clipboard.readText()", "string"},
          {"dsh.host.clipboard.writeText(text)", "{ ok: true }"},
          {"dsh.host.searchSessions(query)", "{ items: [{ sessionId, snippet }], hasMore: boolean } (最多 20 条，摘要最多 240 码点)"},
          {"dsh.host.workspaceFiles.scopeOf(sessionId)", "{ sessionId, roots: [{ host: { kind: 'local' } | { kind: 'exec-host', id }, rootDir }] } (会话当前主机绑定；未知会话为 null)"},
          {"dsh.host.workspaceFiles.list(sessionId, location)", "{ path, entries: [{ name, type: 'file'|'directory'|'other', size? }], truncated } (location={ path, hostId? }；path 必须绝对，目录限于授权根，path 为相对根的分隔路径)"},
          {"dsh.host.workspaceFiles.stat(sessionId, location)", "{ absolutePath, version, bytes? } (location={ path, hostId? }；path 必须绝对)"},
          {"dsh.host.workspaceFiles.read(sessionId, location, { offset?, limit? } = {})", "{ absolutePath, version, bytes?, offset, text, lines, eof } (location={ path, hostId? }；path 必须绝对)"},
          {"dsh.host.workspaceFiles.readBytes(sessionId, location, { range?: { offset?, length? }, baseFile? } = {})", "{ absolutePath, version, bytes?, offset, data: Uint8Array, eof } (location={ path, hostId? }；无 baseFile 时 path 必须绝对；有绝对 baseFile 时 path 相对 baseFile 目录；无 range 整文件上限 32 MiB；range 窗口上限 2 MiB；raw JSON-RPC 的 data 为 base64 并带 dataEncoding='base64')"},
          {"dsh.host.workspaceFiles.search(sessionId, location, { query, excludedPaths?, includeHidden?, respectGitignore? })", "{ matches: [{ path, type }], truncated, incomplete } (location={ path, hostId? }；path 必须绝对且目录限于授权根，结果相对所搜目录；respectGitignore=true 时应用 ignore 规则；exec-host 远程序列用 rg --files，不支持监听/变更流)"}}},
        {"nativeSlots",
         {{"sidebar.workspace_groups", "sidebarGroups: [{ modeId, labelZh, labelEn, icon, managePageId, ackedActionSeq, groups: [{ id, label, color, icon, pinned, badge }], assignments: { workspaceIdOrPathKey: groupId } }]"},
          {"menus", "menus: [{ menuId, slot ('workspace.context'|'session.context'|'sidebar.header_add'|'sidebar.view_options'), labelZh, labelEn, icon, when, actionId, order, divided, danger }]"},
          {"chat.header_bar", "headerBar: { priority, items: [{ id, title, icon, status ('running'|'idle'|''), running, dotColor, badge, tooltip, active, closable }], trailingActions: [{ id, label, icon, tooltip }] }; emits slot_action(slot='chat.header_bar', action='tab_click'|'tab_close'|'trailing_action', payload={ id })"},
          {"chat.corner_overlay", "cornerOverlays: [{ id, title, summary, badge, icon, collapsed, items: [{ id, text, status ('pending'|'in_progress'|'done'|'failed'), detail }], actions: [{ id, label, icon, tooltip }] }]; emits slot_action(slot='chat.corner_overlay', action='item_click'|'action_click', payload={ overlayId, itemId|actionId })"},
          {"sidebar.session.badges", "sessionBadges: { [sessionId]: [{ icon, color, tooltip }] }"},
          {"composer_and_message_actions", "actions: [{ id, slot ('composer'|'message'), labelZh, labelEn, icon, badge, actionId, promptTemplate, dockTabKind, active, disabled }]"},
          {"conversation.session.panel.activity.item.actions", "sessionPanelActivityActions: [{ activityId, id, labelZh, labelEn, icon, tooltipZh, tooltipEn, actionId, order, disabled }]; emits slot_action(slot='conversation.session.panel.activity.item.actions', action=actionId, payload={ activityId, itemId, targetId, sessionId })"},
          {"toast", "dsh.host.toast(msg, tone, { actionLabel, actionId, actionPayload }) emits slot_action(slot='toast', action=actionId, payload=actionPayload)"},
          {"dynamic_registration", "dsh.slots.register({ name, id (list) | key+optional id (keyed), order, priority, ...entry fields, store? }, componentModule?) -> disposer; names: composer.actions (rc.4 conversation.input.left), message.actions (conversation.chat.assistant-actions), conversation.session.panel.activity.item.actions (keyed), sidebar.workspaces.header.action, chat.corner_overlay, chat.header_bar, sidebar.session.badges (sessionId 可省略，回退条目 id), workspace.mark (workspaceId/pathKey 可省略，回退条目 id), sidebar.workspace_groups (id 即 modeId), surface.plugin.page (React Slot Surface list) and settings.section (React settings section list, rendered under Settings > Plugin settings; title/titleEn are display labels); componentModule is an ESM path relative to ui.web_root, props/locale are forwarded to the React component; same cell + same priority throws, lower priority shadows; dsh.slots.defineStore({ init, actions }) returns a seat whose seat.dispatch(action, payload) projects the new state onto the entry fields; dsh.slots.inject(name, factory) runs immediately for declared native slots and throws a normal Error for an undeclared name, accepts a disposer or iterable of disposers, and returns an idempotent disposer; requires capability ui_contributions"}}},
        {"webSlots", {"nav_pages", "dock_tabs", "overlays", "chat.tool_cards (plugin_card | plugin_webview)"}},
        {"agentHooks",
         {"session.bootstrap", "step.prepare (alias: before_step)", "tool.pre_execute (alias: before_tool)",
          "tool.post_execute (alias: after_tool)", "turn.stopping (alias: turn_stopping)"}},
        {"subscribeEvents",
         {{"workspaces_changed", "{ workspaces: [{ id, path, pathKey, name, isRemote, sessionCount, activeCount, archivedCount, runningCount, unreadCount, pendingCount, failedCount }], workspaceSnapshotReady, activeWorkspacePath, activeWorkspaceKey }"},
          {"active_session_changed", "{ sessionId, title, cwd, workspaceKey, preset, running }"},
          {"session_lifecycle", "{ sessions: [{ id, title, cwd, workspaceKey, pinned, archived, unread, failed, running, pendingInteraction, createdAtMs, modifiedAtMs, preset }], activeSessionId }"},
          {"active_page_changed", "{ page ('chat'|'plugins'|'schedules'|'plugin_page'), pluginPageId }"},
          {"*", "Subscribe to all host & session events"}}},
        {"themeCssVars",
         {"--dsh-bg-canvas", "--dsh-bg-surface", "--dsh-bg-sidebar", "--dsh-bg-subtle", "--dsh-bg-hover",
          "--dsh-bg-elevated", "--dsh-text-primary", "--dsh-text-secondary", "--dsh-text-muted",
          "--dsh-border-hairline", "--dsh-border-card", "--dsh-accent", "--dsh-accent-soft",
          "--dsh-success", "--dsh-warning", "--dsh-danger"}},
        {"reactSlots", HostApiDispatcher::listSurfaceReactSlots()},
        {"installedPlugins", std::move(installed)},
    };
    return {out.dump(2), false, std::nullopt};
  }

private:
  std::shared_ptr<ServiceRegistry> services_;
};

// 受控开发闭环工具（需审批）：校验插件包目录、原子安装/热重载、查看最近诊断日志与启停卸载
class PluginDevTool final : public agent::ITool {
public:
  explicit PluginDevTool(std::shared_ptr<ServiceRegistry> services) : services_(std::move(services)) {}

  llm::ToolSchema schema() const override {
    return {
        "dshn_plugin_dev",
        "Validate, install/hot-reload, inspect runtime logs, toggle, or uninstall a DSH-N plugin bundle.",
        nlohmann::json::parse(R"({
          "type": "object",
          "properties": {
            "action": {
              "type": "string",
              "enum": ["validate", "install_or_reload", "logs", "enable", "disable", "uninstall"],
              "description": "Development operation to execute."
            },
            "dir": {
              "type": "string",
              "description": "Plugin bundle directory containing plugin.json (required for validate / install_or_reload)."
            },
            "plugin_id": {
              "type": "string",
              "description": "Target plugin ID (required for logs / enable / disable / uninstall)."
            },
            "enable": {
              "type": "boolean",
              "description": "Whether to enable immediately after install_or_reload (default true)."
            },
            "purge_data": {
              "type": "boolean",
              "description": "Whether to also delete isolated dsh-native/plugin-data/<id> on uninstall (default false)."
            }
          },
          "required": ["action"]
        })"),
    };
  }

  bool isMutating() const noexcept override { return true; }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext&) override {
    auto admin = services_ ? services_->get<PluginAdminService>() : nullptr;
    auto ui_reg = services_ ? services_->get<ExternalPluginUiRegistry>() : nullptr;
    if (!admin) return {"PluginAdminService unavailable", true, std::nullopt};

    const std::string action = args.value("action", std::string{});
    const std::string dir_str = args.value("dir", std::string{});
    const std::string plugin_id = args.value("plugin_id", std::string{});

    if (action == "validate") {
      if (dir_str.empty()) return {"'dir' is required for validate", true, std::nullopt};
      auto report = validateBundleDirectory(std::filesystem::path(utf::utf8ToWide(dir_str)), admin);
      return {report.dump(2), !report.value("valid", false), std::nullopt};
    }

    if (action == "install_or_reload") {
      if (dir_str.empty()) return {"'dir' is required for install_or_reload", true, std::nullopt};
      const std::filesystem::path src_dir(utf::utf8ToWide(dir_str));
      auto report = validateBundleDirectory(src_dir, admin);
      if (!report.value("valid", false)) {
        return {report.dump(2), true, std::nullopt};
      }
      const bool enable_now = args.value("enable", true);
      auto installed = admin->installBundleFromDirectory(src_dir, enable_now);
      if (!installed) {
        return {nlohmann::json{{"ok", false}, {"code", installed.error().code}, {"error", installed.error().message}}
                    .dump(2),
                true, std::nullopt};
      }
      const std::string pid = installed.value();
      nlohmann::json res = {{"ok", true}, {"pluginId", pid}, {"warnings", report["warnings"]}};
      if (auto info = admin->getPluginInfo(pid); info.has_value()) {
        res["state"] = stateToString(info->state);
        res["lastError"] = info->last_error;
      }
      if (ui_reg) {
        if (auto entry = ui_reg->find(pid); entry.has_value() && entry->endpoint) {
          res["recentLogs"] = entry->endpoint->recentLogs();
        }
      }
      return {res.dump(2), false, std::nullopt};
    }

    if (action == "logs") {
      if (plugin_id.empty()) return {"'plugin_id' is required for logs", true, std::nullopt};
      nlohmann::json res = {{"pluginId", plugin_id}};
      if (auto info = admin->getPluginInfo(plugin_id); info.has_value()) {
        res["state"] = stateToString(info->state);
        res["lastError"] = info->last_error;
      } else {
        return {"Unknown plugin: " + plugin_id, true, std::nullopt};
      }
      if (ui_reg) {
        if (auto entry = ui_reg->find(plugin_id); entry.has_value() && entry->endpoint) {
          res["recentLogs"] = entry->endpoint->recentLogs();
        }
      }
      return {res.dump(2), false, std::nullopt};
    }

    if (action == "enable" || action == "disable") {
      if (plugin_id.empty()) return {"'plugin_id' is required", true, std::nullopt};
      auto r = admin->setPluginEnabled(plugin_id, action == "enable");
      if (!r) return {r.error().message, true, std::nullopt};
      return {nlohmann::json{{"ok", true}, {"pluginId", plugin_id}, {"enabled", action == "enable"}}.dump(2), false,
              std::nullopt};
    }

    if (action == "uninstall") {
      if (plugin_id.empty()) return {"'plugin_id' is required for uninstall", true, std::nullopt};
      const bool purge = args.value("purge_data", false);
      auto r = admin->uninstallBundle(plugin_id, purge);
      if (!r) return {r.error().message, true, std::nullopt};
      return {nlohmann::json{{"ok", true}, {"pluginId", plugin_id}, {"purgedData", purge}}.dump(2), false,
              std::nullopt};
    }

    return {"Unsupported action: " + action, true, std::nullopt};
  }

private:
  std::shared_ptr<ServiceRegistry> services_;
};

class PluginDevToolsPlugin final : public IPlugin {
public:
  Result<void> activate(PluginContext& ctx) override {
    ctx.registerTool(std::make_shared<PluginInspectTool>(ctx.serviceRegistryPtr()));
    ctx.registerTool(std::make_shared<PluginDevTool>(ctx.serviceRegistryPtr()));
    return Result<void>::success();
  }
};

}  // namespace

void registerPluginDevToolsPlugin(PluginManager& mgr) {
  PluginManifest m;
  m.id = "plugin-dev-tools";
  m.name_zh = "插件开发与自省工具";
  m.name_en = "Plugin Dev & Introspection Tools";
  m.desc_zh = "为创造模式提供运行时契约自省、插件包校验、热重载与日志诊断工具。";
  m.desc_en = "Provides runtime contract introspection, bundle validation, hot-reload, and log tools for Creator Mode.";
  m.icon = "wrench";
  m.source = PluginSource::Builtin;
  m.default_enabled = true;
  m.listed_by_default = false;
  m.hidden_from_manager = true;
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<PluginDevToolsPlugin>(); });
}

}  // namespace dsh::plugin
