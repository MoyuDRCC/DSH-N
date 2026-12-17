#include "plugin/desktop/desktop_builtins.h"

#include "compat/config_store.h"
#include "plugin/plugin_context.h"
#include "plugin/plugin_manager.h"

#include <memory>
#include <utility>

#ifdef _WIN32
#  include "agent/dynamic_skill_registry.h"
#  include "agent/tool.h"
#  include "llm/types.h"
#  include "plugin/desktop/cua/cua_ptc_bridge.h"
#  include "plugin/desktop/cua/cua_runtime_hub.h"
#  include "plugin/desktop/cua/cua_skill.h"

#  include <algorithm>
#  include <optional>
#  include <string>
#  include <string_view>
#endif

namespace dsh::plugin {

namespace {

#ifdef _WIN32
using namespace cua;

bool readUseSystemInput(const nlohmann::json& args) noexcept {
  if (!args.is_object()) return false;
  if (auto it = args.find("use_system_input"); it != args.end() && it->is_boolean()) {
    return it->get<bool>();
  }
  if (auto it = args.find("useSystemInput"); it != args.end() && it->is_boolean()) {
    return it->get<bool>();
  }
  return false;
}

bool isLevel4CapableInputAction(std::string_view act) noexcept {
  return act == "mouse_move" || act == "click" || act == "toggle_mouse" || act == "drag" ||
         act == "type_text" || act == "paste" || act == "press_key" || act == "send_key_event";
}

bool isReleaseUpAction(std::string_view act, const nlohmann::json& args) noexcept {
  if (act != "toggle_mouse" && act != "send_key_event") return false;
  return toLowerAscii(trimAscii(llm::jsonStrOr(args, "direction"))) == "up";
}

// 仅 scroll 与显式 use_system_input=true 需要 Level 1 系统鼠键；其余 8 个动作默认走 Level 4 后台窗口消息，释放按键永不阻断
bool actionRequiresSystemInput(std::string_view act, const nlohmann::json& args) noexcept {
  if (act == "release_held_inputs" || isReleaseUpAction(act, args)) return false;
  if (act == "scroll") return true;
  if (isLevel4CapableInputAction(act)) return readUseSystemInput(args);
  return false;
}

// 判定动作是否会修改桌面/沙盒窗口状态（只读查询与 up 释放动作不阻塞于暂停门控）
bool isMutatingCuaAction(std::string_view act, bool is_release_up) noexcept {
  if (is_release_up) return false;
  return act != "get_capabilities" && act != "list_apps" && act != "find_apps" &&
         act != "list_windows" && act != "get_state" && act != "list_actions" &&
         act != "get_action_schema" && act != "screenshot" && act != "release_held_inputs";
}

CuaConfig parseCuaConfig(const nlohmann::json& cfg) {
  CuaConfig out;
  if (!cfg.is_object()) return out;
  out.allow_all_apps = llm::jsonBoolOr(cfg, "allow_all_apps", false);
  out.block_system_input = llm::jsonBoolOr(cfg, "block_system_input", true);
  out.max_elements = static_cast<int>(std::clamp<int64_t>(llm::jsonInt64Or(cfg, "max_elements", 2000), 50, 2000));
  out.max_depth = static_cast<int>(std::clamp<int64_t>(llm::jsonInt64Or(cfg, "max_depth", 25), 2, 30));
  out.approval_timeout_ms = std::clamp<int64_t>(llm::jsonInt64Or(cfg, "approval_timeout_ms", 30'000), 0, 600'000);
  out.offer_skill = llm::jsonBoolOr(cfg, "offer_skill", true);
  out.yield_on_user_input = llm::jsonBoolOr(cfg, "yield_on_user_input", true);
  out.preserve_clipboard = llm::jsonBoolOr(cfg, "preserve_clipboard", true);
  out.show_floating_pip = llm::jsonBoolOr(cfg, "show_floating_pip", true);
  out.block_preview = llm::jsonBoolOr(cfg, "block_preview", false);
  out.block_animations = llm::jsonBoolOr(cfg, "block_animations", false);
  out.sandbox_enabled = llm::jsonBoolOr(cfg, "sandbox_enabled", false);
  out.sandbox_backend = llm::jsonStrOr(cfg, "sandbox_backend", "windows_sandbox");
  if (out.sandbox_backend != "windows_sandbox" && out.sandbox_backend != "remote_agent") {
    out.sandbox_backend = "windows_sandbox";
  }
  out.sandbox_workspace_mount = llm::jsonStrOr(cfg, "sandbox_workspace_mount", "readonly");
  if (out.sandbox_workspace_mount != "none" && out.sandbox_workspace_mount != "readonly" &&
      out.sandbox_workspace_mount != "readwrite") {
    out.sandbox_workspace_mount = "readonly";
  }
  out.remote_bind_host = trimAscii(llm::jsonStrOr(cfg, "remote_bind_host"));
  if (cfg.contains("blocked_apps") && cfg["blocked_apps"].is_array()) {
    for (const auto& item : cfg["blocked_apps"]) {
      if (item.is_string()) {
        const std::string s = toLowerAscii(trimAscii(item.get_ref<const std::string&>()));
        if (!s.empty()) out.blocked_apps.push_back(s);
      }
    }
  }
  return out;
}

class ComputerUseTool final : public agent::ITool {
public:
  explicit ComputerUseTool(std::shared_ptr<CuaRuntimeHub> hub) : hub_(std::move(hub)) {}

  llm::ToolSchema schema() const override {
    const auto cfg = hub_->config();
    const bool allow_sys = !cfg.block_system_input || cfg.sandbox_enabled;
    nlohmann::json actions = nlohmann::json::array({
        "get_capabilities", "list_apps", "find_apps", "get_app", "launch_app",
        "list_windows", "activate", "show",
        "get_state", "list_actions", "get_action_schema", "perform_action", "invoke", "set_value", "select_text",
        "screenshot",
        "mouse_move", "click", "toggle_mouse", "drag",
        "type_text", "paste", "press_key", "send_key_event", "release_held_inputs",
    });
    if (allow_sys) {
      actions.push_back("scroll");
    }
    nlohmann::json params = nlohmann::json::parse(R"JSON({
          "type": "object",
          "properties": {
            "action": { "type": "string" },
            "query": { "type": "string", "description": "Search query for find_apps (display name, executable name, or absolute .exe path)" },
            "max_matches": { "type": "integer", "description": "Maximum matches returned by find_apps before AMBIGUOUS_APP (default 20)" },
            "selector": { "type": "string", "description": "App display name, AUMID, or absolute .exe path for get_app" },
            "app_handle": { "type": "string", "description": "Authorized application handle returned by get_app" },
            "window_id": { "type": "string", "description": "Hex HWND string (e.g. 0x1A02B4) from list_windows" },
            "snapshot_id": { "type": "string", "description": "Snapshot ID returned by get_state" },
            "element_id": { "type": "string", "description": "Element reference (e.g. e12) from get_state" },
            "uia_action": { "type": "string", "description": "Action name from list_actions for perform_action or get_action_schema" },
            "argument": { "description": "Optional argument for perform_action (string, number, or object per get_action_schema)" },
            "details": { "type": "boolean", "description": "Include automation_id and window-relative rects in get_state" },
            "show_diff": { "type": "boolean", "description": "Return compact incremental UIA diff since the previous get_state for this window" },
            "max_elements": { "type": "integer", "description": "Max UIA nodes to collect (50..2000)" },
            "max_depth": { "type": "integer", "description": "Max UIA tree depth (2..30)" },
            "x": { "type": "number", "description": "Target X (screenshot pixels, or 0..999 if relative=true)" },
            "y": { "type": "number", "description": "Target Y (screenshot pixels, or 0..999 if relative=true)" },
            "from_x": { "type": "number" }, "from_y": { "type": "number" },
            "to_x": { "type": "number" }, "to_y": { "type": "number" },
            "relative": { "type": "boolean", "description": "Interpret coordinates as 0..999 thousandths of window bounds" },
            "button": { "type": "string", "enum": ["left", "right", "middle"] },
            "clicks": { "type": "integer", "minimum": 1, "maximum": 3 },
            "hold_ms": { "type": "integer", "minimum": 0, "maximum": 5000 },
            "direction": { "type": "string", "enum": ["down", "up"] },
            "modifiers": { "type": "array", "items": { "type": "string" } },
            "duration_ms": { "type": "integer" }, "steps": { "type": "integer" },
            "delta_x": { "type": "number" }, "delta_y": { "type": "number" },
            "text": { "type": "string" }, "value": { "type": "string" },
            "prefix": { "type": "string", "description": "Optional leading context text for select_text disambiguation" },
            "suffix": { "type": "string", "description": "Optional trailing context text for select_text disambiguation" },
            "format": { "type": "string", "enum": ["text", "html"] },
            "selection_type": { "type": "string", "enum": ["text", "cursor_before", "cursor_after"] },
            "key": { "type": "string", "description": "Key name or combo (e.g. Enter, Tab, Ctrl+S, F5)" }
          },
          "required": ["action"]
        })JSON");
    if (allow_sys) {
      params["properties"]["use_system_input"] = {
          {"type", "boolean"},
          {"description",
           "Set true to inject Level 1 physical system mouse/keyboard input (requires foreground window & user approval) "
           "instead of Level 4 background window messages."},
      };
    }
    params["properties"]["action"]["enum"] = std::move(actions);
    return {
        "computer_use",
        allow_sys
            ? "Control authorized Windows desktop applications (locally or inside an isolated sandbox) via UI Automation, "
              "per-window capture, Level 4 background window-message input (default), and opt-in Level 1 system input."
            : "Control authorized Windows desktop applications via UI Automation, per-window capture, and Level 4 background "
              "window-message input (Level 1 physical system mouse/keyboard input is disabled).",
        std::move(params),
    };
  }

  bool isMutating() const noexcept override { return true; }
  bool isConcurrencySafe(const nlohmann::json& args) const noexcept override {
    const std::string a = trimAscii(llm::jsonStrOr(args, "action"));
    return a == "get_capabilities" || a == "list_apps" || a == "find_apps" || a == "list_windows" ||
           a == "get_state" || a == "list_actions" || a == "get_action_schema" || a == "screenshot";
  }
  std::string promptGuidance() const override {
    const auto cfg = hub_->config();
    return builtinCuaToolGuidance(!cfg.block_system_input || cfg.sandbox_enabled);
  }
  std::string ptcFacadeDts() const override {
    const auto cfg = hub_->config();
    return buildCuaPtcFacadeDts(!cfg.block_system_input || cfg.sandbox_enabled);
  }
  std::string ptcFacadeBootstrapJs() const override {
    return buildCuaPtcFacadeJs();
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view /*workspace_root*/) const override {
    const std::string act = trimAscii(llm::jsonStrOr(args, "action"));
    std::string sub = llm::jsonStrOr(args, "selector");
    if (sub.empty()) sub = llm::jsonStrOr(args, "element_id");
    if (sub.empty()) sub = llm::jsonStrOr(args, "key");
    if (sub.empty()) sub = llm::jsonStrOr(args, "window_id");
    return {"generic", "Computer Use · " + (act.empty() ? "action" : act), sub, ""};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string act = trimAscii(llm::jsonStrOr(args, "action"));
    if (act.empty()) return {"INVALID_ARGUMENT: action is required", true};
    // 严格拒绝内部 RPC 保留动作（如 _clipboard_get / _clipboard_set / _resolve_app / _clear_session）
    if (act.front() == '_') {
      return {"INVALID_ARGUMENT: Internal computer_use action '" + act + "' is not callable", true};
    }
    if (ctx.stop.stop_requested()) return {"CANCELLED: Tool call cancelled", true};

    // 在任何急停/人工接管早退门控前登记本轮 CUA 根会话，确保 turn/end 时正常复位全局急停标志
    hub_->markSessionUsedCua(ctx.session_id);

    // 双击 Esc 急停后持续拦截本轮内后续调用（含 PTC try/catch 循环），直到轮次结束或用户主动恢复
    if (hub_->yieldGuard().isEmergencyStopped()) {
      return {"USER_INTERRUPTED: Automation emergency-stopped by user; wait for next turn or resume", true};
    }

    const auto cfg = hub_->config();
    const bool requires_sys = actionRequiresSystemInput(act, args);
    const bool is_release_up = isReleaseUpAction(act, args);
    // 宿主机 block_system_input 仅约束本机桌面 Level 1 系统键鼠；隔离沙盒不抢占宿主机，绝不被宿主机开关误拦截
    if (!cfg.sandbox_enabled && cfg.block_system_input && requires_sys) {
      return {"SYSTEM_INPUT_BLOCKED: System mouse/keyboard input action '" + act +
                  "' is disabled. System input is disabled by the user in Computer Use settings, so you cannot request it.",
              true};
    }
    auto makeStopInterruptResult = [&](const char* takeover_msg) -> agent::ToolResult {
      if (hub_->yieldGuard().isEmergencyStopped()) {
        return {"USER_INTERRUPTED: " + std::string(takeover_msg), true};
      }
      return {"CANCELLED: Tool call cancelled", true};
    };

    auto checkSandboxGates = [&](bool mutating) -> std::optional<agent::ToolResult> {
      if (hub_->yieldGuard().isEmergencyStopped()) {
        return agent::ToolResult{
            "USER_INTERRUPTED: Automation emergency-stopped by user; wait for next turn or resume", true};
      }
      if (ctx.stop.stop_requested()) {
        return agent::ToolResult{"CANCELLED: Tool call cancelled", true};
      }
      if (!hub_->waitWhileManualTakeover(ctx.stop)) {
        return makeStopInterruptResult("Automation interrupted during manual takeover");
      }
      if (mutating) {
        const auto pw = hub_->waitIfSandboxPaused(ctx.session_id, ctx.stop);
        if (pw == CuaUserYieldGuard::PauseOutcome::EmergencyStopped) {
          return agent::ToolResult{"USER_INTERRUPTED: User stopped Computer Use automation", true};
        }
        if (pw == CuaUserYieldGuard::PauseOutcome::Cancelled) {
          return agent::ToolResult{"CANCELLED: Tool call cancelled while paused", true};
        }
        if (pw == CuaUserYieldGuard::PauseOutcome::ResumedReobserve) {
          return agent::ToolResult{
              "USER_RESUMED_REOBSERVE: User paused and resumed automation; re-check window state via get_state or screenshot before acting",
              true};
        }
        if (!hub_->waitWhileManualTakeover(ctx.stop)) {
          return makeStopInterruptResult("Automation interrupted during manual takeover");
        }
      }
      return std::nullopt;
    };

    // 沙盒/远程模式下将外层取消令牌与急停信号合并，确保 PiP 急停可即时中止在途沙盒启动与长耗时 RPC
    std::stop_source sbx_stop_src;
    std::stop_callback sbx_outer_cb(ctx.stop, [&sbx_stop_src]() { sbx_stop_src.request_stop(); });
    CuaUserYieldGuard::ScopedStopLink sbx_emerg_link(
        cfg.sandbox_enabled ? &hub_->yieldGuard() : nullptr, &sbx_stop_src, /*cancel_on_pause=*/false);
    const std::stop_token exec_stop = cfg.sandbox_enabled ? sbx_stop_src.get_token() : ctx.stop;

    if (cfg.sandbox_enabled) {
      std::string sbx_err;
      if (!hub_->ensureSandboxReady(ctx.workspace_root, sbx_err, exec_stop)) {
        if (hub_->yieldGuard().isEmergencyStopped()) {
          return {"USER_INTERRUPTED: User stopped Computer Use automation", true};
        }
        if (ctx.stop.stop_requested()) {
          return {"CANCELLED: Sandbox startup cancelled", true};
        }
        return {"SANDBOX_UNAVAILABLE: " + (sbx_err.empty() ? "Sandbox backend is not ready" : sbx_err), true};
      }
      if (!hub_->waitWhileManualTakeover(ctx.stop)) {
        return makeStopInterruptResult("Automation interrupted during manual takeover");
      }
    }

    // 解析应用授权：get_app 走两段式（先由当前后端只读解析应用身份，再由宿主机统一授权）
    std::optional<CuaAppInfo> auth_app;
    if (act == "get_app") {
      hub_->beginActionTrace(ctx.session_id, act, llm::jsonStrOr(args, "selector"), "");
      struct TraceEnd { CuaRuntimeHub* h; ~TraceEnd() { h->endActionTrace(); } } te{hub_.get()};

      CuaBackendRequest r_req{ctx.session_id, "_resolve_app", args, std::nullopt, cfg, ctx.model_supports_images, ctx.dsh_home};
      const auto resolved = hub_->backendForMode(cfg.sandbox_enabled).execute(r_req, exec_stop);
      if (hub_->yieldGuard().isEmergencyStopped()) {
        return {"USER_INTERRUPTED: User stopped Computer Use automation", true};
      }
      if (!resolved.ok) return {resolved.output, true};
      if (!resolved.program_value || !resolved.program_value->is_object()) {
        return {"INTERNAL_ERROR: Invalid application resolution payload from CUA backend", true};
      }

      const auto& j = *resolved.program_value;
      CuaAppInfo app;
      app.app_id = llm::jsonStrOr(j, "app_id");
      app.display_name = llm::jsonStrOr(j, "display_name");
      app.exe_path = llm::jsonStrOr(j, "exe_path");
      app.aumid = llm::jsonStrOr(j, "aumid");
      app.running = llm::jsonBoolOr(j, "running", false);
      app.window_count = static_cast<int>(llm::jsonIntOr(j, "window_count", 0));

      auto handle = hub_->consent().ensureAppAuthorized(
          ctx.session_id, ctx.call_id, ctx.delegation_depth, app, ctx.interaction, ctx.stop);
      if (!handle) return {handle.error().code + ": " + handle.error().message, true};
      // 授权弹窗可能阻塞较久：重新复核最新配置与急停/暂停/人工接管状态，杜绝审批期间状态漂移后越权启动应用
      const auto live_cfg = hub_->config();
      if (live_cfg.sandbox_enabled != cfg.sandbox_enabled ||
          (live_cfg.sandbox_enabled && live_cfg.sandbox_backend != cfg.sandbox_backend)) {
        return {"CONFIG_CHANGED: Computer Use execution mode changed during approval; retry get_app", true};
      }
      if (hub_->yieldGuard().isEmergencyStopped()) {
        return {"USER_INTERRUPTED: Automation emergency-stopped by user; wait for next turn or resume", true};
      }
      const bool will_launch = !app.running && (!app.exe_path.empty() || !app.aumid.empty());
      if (live_cfg.sandbox_enabled) {
        if (auto gate = checkSandboxGates(will_launch)) return *gate;
      }
      hub_->recordSessionAppAccess(ctx.session_id, app);

      // 若目标应用未运行，在获得用户授权后于后台自动启动（定向投递到已校验模式对应的后端）
      if (will_launch) {
        CuaBackendRequest launch_req{ctx.session_id, "launch_app", nlohmann::json::object(),
                                     app, live_cfg, ctx.model_supports_images, ctx.dsh_home};
        const auto launched = hub_->backendForMode(live_cfg.sandbox_enabled).execute(launch_req, exec_stop);
        if (hub_->yieldGuard().isEmergencyStopped()) {
          return {"USER_INTERRUPTED: User stopped Computer Use automation", true};
        }
        if (!launched.ok) return {launched.output, true};
        app.running = true;
      }

      CuaBackendRequest lw_req{ctx.session_id, "list_windows", nlohmann::json::object(), app, live_cfg, ctx.model_supports_images, ctx.dsh_home};
      const auto lw = hub_->backendForMode(live_cfg.sandbox_enabled).execute(lw_req, exec_stop);
      if (hub_->yieldGuard().isEmergencyStopped()) {
        return {"USER_INTERRUPTED: User stopped Computer Use automation", true};
      }
      nlohmann::json warr = (lw.ok && lw.program_value && lw.program_value->contains("windows"))
                                ? (*lw.program_value)["windows"]
                                : nlohmann::json::array();
      nlohmann::json out = {{"app_handle", *handle}, {"app_id", app.app_id}, {"name", app.display_name},
                            {"exe_path", app.exe_path}, {"aumid", app.aumid},
                            {"running", !warr.empty()}, {"windows", std::move(warr)}};
      agent::ToolResult tr;
      tr.output = out.dump(2);
      tr.program_value = std::move(out);
      return tr;
    }

    const bool is_uia_snap_action =
        (act == "list_actions" || act == "perform_action" || act == "invoke" ||
         act == "set_value" || act == "select_text");
    const bool needs_app = (act != "get_capabilities" && act != "list_apps" && act != "find_apps" &&
                            !is_uia_snap_action && act != "get_action_schema" &&
                            act != "release_held_inputs" && !is_release_up);
    if (needs_app) {
      auto resolved = hub_->consent().resolveAuthorizedApp(ctx.session_id, llm::jsonStrOr(args, "app_handle"));
      if (!resolved) return {resolved.error().code + ": " + resolved.error().message, true};
      auth_app = std::move(*resolved);
      hub_->recordSessionAppAccess(ctx.session_id, *auth_app);
    } else if (is_release_up) {
      const std::string handle = trimAscii(llm::jsonStrOr(args, "app_handle"));
      if (!handle.empty()) {
        if (auto resolved = hub_->consent().resolveAuthorizedApp(ctx.session_id, handle)) {
          auth_app = std::move(*resolved);
        }
      }
    }

    // 仅本机桌面请求 Level 1 系统键鼠（scroll 或 use_system_input=true）时执行每会话二次审批门控；Level 4 后台消息无需审批
    if (!cfg.sandbox_enabled && !cfg.block_system_input && requires_sys) {
      auto sys_auth = hub_->consent().ensureSystemInputAuthorized(
          ctx.session_id, ctx.call_id, ctx.delegation_depth, ctx.interaction, ctx.stop);
      if (!sys_auth) {
        return {sys_auth.error().code + ": " + sys_auth.error().message, true};
      }
    }

    // 审批门控返回后复核实时配置与应用授权，防止阻塞期间切换沙盒/后端、开启 block_system_input 或撤销应用授权导致越权
    const auto live_cfg = hub_->config();
    if (live_cfg.sandbox_enabled != cfg.sandbox_enabled ||
        (live_cfg.sandbox_enabled && live_cfg.sandbox_backend != cfg.sandbox_backend)) {
      return {"CONFIG_CHANGED: Computer Use execution mode changed during approval; retry action", true};
    }
    if (!live_cfg.sandbox_enabled && live_cfg.block_system_input && requires_sys) {
      return {"SYSTEM_INPUT_BLOCKED: System mouse/keyboard input action '" + act +
                  "' is disabled. System input is disabled by the user in Computer Use settings, so you cannot request it.",
              true};
    }
    if (needs_app) {
      auto recheck = hub_->consent().resolveAuthorizedApp(ctx.session_id, llm::jsonStrOr(args, "app_handle"));
      if (!recheck) return {recheck.error().code + ": " + recheck.error().message, true};
      auth_app = std::move(*recheck);
    }
    if (hub_->yieldGuard().isEmergencyStopped()) {
      return {"USER_INTERRUPTED: Automation emergency-stopped by user; wait for next turn or resume", true};
    }
    if (live_cfg.sandbox_enabled) {
      if (auto gate = checkSandboxGates(isMutatingCuaAction(act, is_release_up))) return *gate;
      if (is_uia_snap_action) {
        const std::string snap_id = trimAscii(llm::jsonStrOr(args, "snapshot_id"));
        if (!hub_->isRemoteSnapshotValid(ctx.session_id, snap_id)) {
          return {"STALE_SNAPSHOT: UIA snapshot is missing or was invalidated; call get_state again", true};
        }
      }
    }
    const uint64_t pre_remote_snap_epoch =
        (live_cfg.sandbox_enabled && act == "get_state") ? hub_->remoteSnapshotEpoch() : 0;

    hub_->beginActionTrace(ctx.session_id, act, auth_app ? auth_app->display_name : std::string{}, "");
    struct TraceEnd { CuaRuntimeHub* h; ~TraceEnd() { h->endActionTrace(); } } te{hub_.get()};

    CuaBackendRequest req;
    req.session_id = ctx.session_id;
    req.action = act;
    req.args = args;
    req.authorized_app = auth_app;
    req.config = live_cfg;
    req.model_supports_images = ctx.model_supports_images;
    req.dsh_home = ctx.dsh_home;

    auto resp = hub_->backendForMode(live_cfg.sandbox_enabled).execute(req, exec_stop);
    if (live_cfg.sandbox_enabled && hub_->yieldGuard().isEmergencyStopped()) {
      return {"USER_INTERRUPTED: User stopped Computer Use automation", true};
    }
    if (live_cfg.sandbox_enabled && resp.ok && act == "get_state" &&
        resp.program_value && resp.program_value->is_object()) {
      const std::string snap_id = trimAscii(llm::jsonStrOr(*resp.program_value, "snapshot_id"));
      if (!snap_id.empty()) {
        hub_->recordRemoteSnapshot(ctx.session_id, snap_id, pre_remote_snap_epoch);
      }
    }

    // 记录点击/拖拽归一化落点，供悬浮画中画实时渲染视觉反馈（显式类型校验，防远端异常 JSON 抛异常）
    if (resp.ok && resp.meta && resp.meta->is_object()) {
      auto mit = resp.meta->find("marker_action");
      if (mit != resp.meta->end() && mit->is_string()) {
        auto readNum = [&](const char* k) -> double {
          auto it = resp.meta->find(k);
          return (it != resp.meta->end() && it->is_number()) ? it->get<double>() : -1.0;
        };
        const double nx = readNum(live_cfg.sandbox_enabled ? "screen_nx" : "win_nx");
        const double ny = readNum(live_cfg.sandbox_enabled ? "screen_ny" : "win_ny");
        hub_->recordActionMarker(nx, ny, mit->get_ref<const std::string&>());
      }
    }

    // get_capabilities 补充宿主机授权模式与执行模式标识
    if (resp.ok && act == "get_capabilities" && resp.program_value && resp.program_value->is_object()) {
      auto j = *resp.program_value;
      j["allow_all_apps"] = hub_->isSessionAllowAll(ctx.session_id);
      j["execution_mode"] = live_cfg.sandbox_enabled ? live_cfg.sandbox_backend : "local";
      resp.output = j.dump(2);
      resp.program_value = std::move(j);
    }

    agent::ToolResult tr;
    tr.is_error = !resp.ok;
    tr.output = std::move(resp.output);
    tr.meta = std::move(resp.meta);
    tr.program_value = std::move(resp.program_value);

    // 截屏图片统一在宿主机落盘至 AttachmentStore 并封装多模态块
    if (resp.ok && !resp.image_bytes.empty() && ctx.attachments) {
      if (auto stored = ctx.attachments->putBytes(resp.image_bytes)) {
        const std::string canonical_id = compat::canonicalAttachmentId(stored.value());
        if (tr.meta && tr.meta->is_object()) (*tr.meta)["attachmentId"] = canonical_id;
        llm::ContentBlock img;
        img.type = llm::ContentBlock::Type::Image;
        img.image_hash = canonical_id;
        img.image_media_type = resp.image_media_type.empty() ? "image/png" : resp.image_media_type;
        img.image_width = resp.image_width;
        img.image_height = resp.image_height;
        img.file_bytes = static_cast<int64_t>(resp.image_bytes.size());
        if (auto meta = compat::inspectImageBytes(resp.image_bytes)) {
          img.image_media_type = meta->media_type;
          img.image_width = meta->width;
          img.image_height = meta->height;
        }
        tr.extra_blocks.push_back(std::move(img));
      }
    }

    // 30 秒窗口观察期内若目标窗口失焦或关闭，向模型注入一次性 <system-reminder> 重新观察提示
    if (const auto notices = hub_->takeWindowActivityNotices(ctx.session_id); !notices.empty()) {
      std::string summary;
      for (const auto& n : notices) {
        if (!summary.empty()) summary += "; ";
        summary += "window " + n.window_id + " (" + n.source + ")";
      }
      llm::Message rem;
      rem.role = llm::Message::Role::User;
      llm::ContentBlock blk;
      blk.type = llm::ContentBlock::Type::Text;
      blk.text = "<system-reminder>External window activity occurred on monitored Computer Use window(s): " + summary +
                 ". Re-verify window state with get_state or screenshot before assuming previous layout or focus.</system-reminder>";
      rem.content.push_back(std::move(blk));
      tr.deferred_messages.push_back(std::move(rem));
    }

    // 仍有按住键时附带跨轮提醒
    if (!tr.is_error && !resp.held_labels.empty()) {
      std::string list;
      for (size_t i = 0; i < resp.held_labels.size(); ++i) {
        if (i > 0) list += ", ";
        list += resp.held_labels[i];
      }
      llm::Message rem;
      rem.role = llm::Message::Role::User;
      llm::ContentBlock blk;
      blk.type = llm::ContentBlock::Type::Text;
      blk.text = "<system-reminder>Computer Use currently holds these inputs down: [" + list +
                 "]. Release them with send_key_event/toggle_mouse(direction=\"up\") or release_held_inputs when finished.</system-reminder>";
      rem.content.push_back(std::move(blk));
      tr.deferred_messages.push_back(std::move(rem));
    }
    return tr;
  }

private:
  std::shared_ptr<CuaRuntimeHub> hub_;
};

// 动态提供内置 computer-use 技能，使 <available_skills>、skill 工具与 /computer-use 统一解析并实时响应 offer_skill 变更
class ComputerUseSkillProvider final : public agent::ISkillProvider {
public:
  explicit ComputerUseSkillProvider(std::shared_ptr<CuaRuntimeHub> hub)
      : hub_(std::move(hub)) {}

  std::string providerId() const override { return "computer-use"; }

  std::vector<agent::DynamicSkillEntry> listSkills(const agent::SkillQueryContext& ctx) const override {
    if (!hub_ || !hub_->consent().offerSkill() || ctx.is_remote_host) {
      return {};
    }
    agent::DynamicSkillEntry entry;
    entry.name = "computer-use";
    entry.description = std::string(builtinComputerUseSkillDescription());
    entry.model_invocable = true;
    entry.user_invocable = true;
    entry.provider_id = "computer-use";
    entry.load_markdown = []() -> std::optional<std::string> {
      return std::string(builtinComputerUseSkillMarkdown());
    };
    return {std::move(entry)};
  }

private:
  std::shared_ptr<CuaRuntimeHub> hub_;
};
#endif

class ComputerUsePlugin final : public IPlugin {
public:
  Result<void> activate(PluginContext& ctx) override {
#ifndef _WIN32
    // 桌面操控仅支持 Windows；非 Windows 平台共用开启 ui-cua 的 $DSH_HOME 时跳过注册工具、技能与服务
    (void)ctx;
    return Result<void>::success();
#else
    const CuaConfig init_cfg = parseCuaConfig(ctx.config());
    hub_ = std::make_shared<CuaRuntimeHub>(ctx.dshHome());
    hub_->applyConfig(init_cfg);

    // 绑定父会话链路解析器，使委托子智能体自动继承根会话的已允许应用授权
    auto smgr = ctx.sessionManagerPtr();
    hub_->consent().setRootSessionResolver([smgr](std::string_view sid) -> std::string {
      std::string cur(sid);
      if (!smgr || cur.empty()) return cur;
      for (int hop = 0; hop < 8; ++hop) {
        auto hdr = smgr->findKnownHeader(cur);
        if (!hdr || !hdr->parent_session || hdr->parent_session->empty() || *hdr->parent_session == cur) {
          break;
        }
        cur = *hdr->parent_session;
      }
      return cur;
    });

    // 通过 DynamicSkillRegistry 动态提供 computer-use 技能正文与目录（纯内存托管，无需启动期落盘 SKILL.md）
    {
      const bool skill_disabled = ctx.isComponentDisabled("skill", "computer-use");
      ctx.recordComponent({"skill", "computer-use", std::string(builtinComputerUseSkillDescription()),
                           !skill_disabled, true,
                           "Windows 桌面自动化操作指南技能（UIA 优先、坐标映射与输入安全约定）"});
      dyn_skills_ = ctx.dynamicSkills();
      if (!skill_disabled && dyn_skills_) {
        auto provider = std::make_shared<ComputerUseSkillProvider>(hub_);
        auto reg = std::make_shared<agent::DynamicSkillRegistry::Registration>(
            dyn_skills_->registerProviderScoped(std::move(provider)));
        ctx.defer([this, reg]() mutable {
          reg->reset();
          dyn_skills_.reset();
        });
      }
    }

    auto hub = hub_;
    ctx.provideService<CuaAccessService>(hub);
    ctx.defer([this, hub]() {
      hub->shutdown();
      hub_.reset();
    });

    ctx.on<agent::SessionDisposedNotice>([hub](const agent::SessionDisposedNotice& ev) {
      hub->clearSession(ev.session_id);
    });
    ctx.on<agent::SessionEventNotice>([hub](const agent::SessionEventNotice& ev) {
      if (ev.event.type == "turn/end") {
        hub->onTurnEnd(ev.session.session_id);
      }
    });

    // CUA 采用按应用显式授权（允许此应用 / 允许所有应用 / 拒绝）+ 硬黑名单，放行已授权路径避免双重弹窗打扰
    ctx.intercept<agent::ToolPreExecuteContext>(
        [](agent::ToolPreExecuteContext& pre, const std::function<void()>& next) {
          if (pre.tool_name == "computer_use") {
            pre.propose(agent::ApprovalDecision::Allow, "Governed by Computer Use per-application consent");
          }
          next();
        });

    ctx.registerTool(std::make_shared<ComputerUseTool>(hub_));
    return Result<void>::success();
#endif
  }

  bool onConfigChanged(const nlohmann::json& new_cfg) override {
#ifndef _WIN32
    (void)new_cfg;
    return true;
#else
    if (!hub_) return false;
    const bool prev_offer = hub_->consent().config().offer_skill;
    const CuaConfig parsed = parseCuaConfig(new_cfg);
    hub_->applyConfig(parsed);
    if (dyn_skills_ && parsed.offer_skill != prev_offer) {
      dyn_skills_->invalidate();
    }
    return true;
#endif
  }

#ifdef _WIN32
private:
  std::shared_ptr<CuaRuntimeHub> hub_;
  std::shared_ptr<agent::DynamicSkillRegistry> dyn_skills_;
#endif
};

constexpr const char* kCuaDetailZh = R"MD(### 当前版本说明（DSH-N 原生实现）

当前版本基于原生 Windows C++20 实现，不依赖外部 Node/Electron 辅助进程，并提供以下扩展能力：

- **本机防抢占（默认）**：优先通过 `IUIAutomation2` 语义树与 WGC 窗口捕获在后台操控应用，配合目标窗口光晕边框、虚拟指针、剪贴板无损恢复、物理键鼠自动礼让与实时预览浮窗。
- **隔离沙盒（可选，默认关闭）**：支持 Windows Sandbox（免端口目录通信）与 Hyper-V VM / 远程 Windows 代理，完全不抢占宿主机键鼠与焦点。
- **权限与安全**：支持按应用显式授权（允许一次 / 始终允许 / 拒绝 / 始终拒绝）、子代理继承、全局黑名单及自身窗口保护。
)MD";

constexpr const char* kCuaDetailEn = R"MD(### Current Version Notes (DSH-N Native)

This build uses a pure native Windows C++20 implementation with no external helper runtime, adding the following capabilities:

- **Local Anti-Contention Mode (Default)**: Uses `IUIAutomation2` and WGC window capture in the background with target window glow, smooth virtual pointer, lossless clipboard restoration, physical input yield guard, and floating live preview.
- **Isolated Sandbox Mode (Opt-In, Off by Default)**: Supports Windows Sandbox (zero-port MappedFolder IPC) and Hyper-V VM / Remote Windows agents with zero host input contention.
- **Permissions & Safety**: Per-application consent (allow once / always allow / deny / always deny), delegated subagent inheritance, global blocklist, and self-window protection.
)MD";

}  // namespace

void registerComputerUsePlugin(PluginManager& mgr) {
  PluginManifest m;
  m.id = "computer-use";
  m.package_name = "@deepseek-ai/dsh-cua";
  m.name_zh = "自动电脑操作";
  m.name_en = "Computer use";
  m.desc_zh = "允许智能体直接操作电脑上的应用程序。";
  m.desc_en = "Allow the agent to directly control applications on your computer.";
  m.detail_zh = kCuaDetailZh;
  m.detail_en = kCuaDetailEn;
  m.icon = "computer-use";
  m.experimental = false;
  m.listed_by_default = true;
  m.default_enabled = compat::kDefaultCuaEnabled;
  m.user_toggleable = true;
#ifndef _WIN32
  m.hidden_from_manager = true;
#endif
  m.config_schema = {
      {"block_system_input", "禁止请求使用系统鼠标和键盘", "Block system mouse and keyboard input requests",
       "默认开启（禁止 Level 1 系统键鼠，仍可使用 UI Automation、截屏与 Level 4 后台窗口消息）；关闭后允许按需申请系统键鼠（对应 ui-cua.blockSystemInput）。",
       "Blocked by default (UI Automation, screenshots, and Level 4 background window messages remain available). Turn off to allow requesting Level 1 system input (ui-cua.blockSystemInput).",
       ConfigFieldKind::Bool, true},
      {"block_preview", "关闭实时预览", "Disable live previews",
       "开启后关闭智能体操作应用时的窗口实时预览浮窗（对应 ui-cua.blockPreview）。",
       "Hide live previews of automated app windows inside DeepSeek Harness (ui-cua.blockPreview).",
       ConfigFieldKind::Bool, false},
      {"block_animations", "关闭操作动画", "Disable operation animations",
       "开启后关闭虚拟指针和边框的动态过渡动画，切换为静态呈现以降低延迟与资源占用（对应 ui-cua.blockAnimations）。",
       "Disable virtual cursor and border transition animations for lower latency and resource usage (ui-cua.blockAnimations).",
       ConfigFieldKind::Bool, false},
      {"offer_skill", "向模型提供内置桌面操作技能", "Provide built-in Computer Use skill",
       "默认开启；关闭后不再向会话技能目录暴露 computer-use 操作规范技能。",
       "Enabled by default; disable to stop exposing the built-in computer-use workflow skill.",
       ConfigFieldKind::Bool, true},
      {"approval_timeout_ms", "授权审批等待超时（毫秒）", "Approval prompt timeout (ms)",
       "应用授权与系统键鼠审批卡片等待响应的超时时间（0 表示不超时，默认 30000ms）。",
       "Timeout in milliseconds for app/system-input approval prompts (0 disables timeout, default 30000ms).",
       ConfigFieldKind::Int, 30000, 0, 600000},
      {"allow_all_apps", "允许所有应用（不再逐个询问）", "Allow all apps (skip per-app prompts)",
       "开启后自动放行除黑名单外的全部桌面应用；关闭时默认首次访问应用弹窗确认。",
       "Allow all non-blocked apps without prompting.", ConfigFieldKind::Bool, false},
      {"yield_on_user_input", "物理键鼠自动礼让暂停", "Auto-yield on physical input",
       "本机模式下检测到物理鼠标移动或键盘按键时立即暂停操控，避免抢鼠标。",
       "Pause local automation immediately when physical mouse or keyboard input is detected.",
       ConfigFieldKind::Bool, true},
      {"preserve_clipboard", "粘贴后自动恢复剪贴板", "Restore clipboard after paste",
       "执行 paste 后自动无损还原宿主机原剪贴板文本。",
       "Snapshot and restore host clipboard text after paste.", ConfigFieldKind::Bool, true},
      {"show_floating_pip", "运行时显示置顶悬浮小窗", "Show floating PiP monitor",
       "桌面操控期间自动展示置顶监控/画中画小窗，支持一键暂停、接管与急停。",
       "Show always-on-top PiP monitor/takeover window while active.", ConfigFieldKind::Bool, true},
      {"sandbox_enabled", "启用隔离沙盒桌面（100% 不抢占宿主机）", "Enable isolated sandbox desktop",
       "默认关闭（走本机模式）；手动开启后在 Windows Sandbox 或远程/VM Windows 中执行并推流至悬浮画中画。",
       "Off by default (local mode). When enabled, runs inside Windows Sandbox or a remote/VM Windows agent.",
       ConfigFieldKind::Bool, false},
      {"sandbox_backend", "沙盒后端类型", "Sandbox backend",
       "选择 Windows Sandbox（免镜像秒开）或远程 / Hyper-V VM 代理（持久化）。",
       "Choose Windows Sandbox or Remote/VM Windows agent.", ConfigFieldKind::Select, "windows_sandbox",
       0, 0, {{"windows_sandbox", "Windows Sandbox（免镜像秒开）"}, {"remote_agent", "Hyper-V VM / 远程 Windows（持久化）"}},
       {{"windows_sandbox", "Windows Sandbox (fast disposable)"}, {"remote_agent", "Hyper-V VM / Remote Windows (persistent)"}}},
      {"sandbox_workspace_mount", "工作区映射权限", "Workspace mount mode",
       "控制本机工作区目录映射到 Windows Sandbox 内的读写权限（默认只读）。",
       "Mount mode for host workspace inside Windows Sandbox (default readonly).", ConfigFieldKind::Select, "readonly",
       0, 0, {{"readonly", "只读映射（推荐）"}, {"readwrite", "可读写映射"}, {"none", "不映射工作区"}},
       {{"readonly", "Read-only (recommended)"}, {"readwrite", "Read-write"}, {"none", "Do not mount"}}},
      {"remote_bind_host", "远程代理监听绑定 IPv4", "Remote agent bind IPv4",
       "可选：固定远程代理 TCP 监听绑定的宿主机局域网 IPv4（留空或 0.0.0.0 表示全网卡监听并自动跳过 WSL/Docker/Hyper-V 虚拟网卡）。",
       "Optional host IPv4 address for the AES-256-GCM remote agent TCP listener (empty or 0.0.0.0 binds all interfaces and auto-selects a physical LAN IPv4).",
       ConfigFieldKind::String, ""},
      {"blocked_apps", "禁止操控的应用/窗口黑名单", "Blocked apps & window keywords",
       "匹配名称、路径或窗口标题的应用始终禁止访问。",
       "Apps matching these keywords are always blocked.", ConfigFieldKind::StringList, nlohmann::json::array()},
      {"max_elements", "单次 UI 树最大元素数", "Max UI elements per snapshot",
       "单次 get_state 收集的最大无障碍节点数（默认 2000）。",
       "Maximum UI Automation elements collected per snapshot (default 2000).", ConfigFieldKind::Int, 2000, 50, 2000},
      {"max_depth", "UI 树最大遍历深度", "Max UI tree depth",
       "单次 get_state 向下遍历的最大层级（默认 25）。",
       "Maximum tree traversal depth per snapshot (default 25).", ConfigFieldKind::Int, 25, 2, 30},
  };
  m.declared_components = {
      {"tool", "computer_use", "26-action Windows desktop & sandbox automation tool (UIA + WGC + Level 4/1 Input)", true, true,
       "26 动作 Windows 桌面与隔离沙盒操控工具（UIA 增量语义树、WGC 截屏、Level 4 后台输入与悬浮画中画）"},
      {"skill", "computer-use", "Native desktop automation workflow skill for Windows Computer Use", true, true,
       "Windows 桌面自动化操作指南技能（UIA 优先、坐标映射与输入安全约定）"},
      {"service", "cua_access", "Real-time capability, consent, yield & sandbox runtime service", true, false,
       "实时能力探测、应用授权、礼让暂停与隔离沙盒控制服务"},
  };
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<ComputerUsePlugin>(); });
}

}  // namespace dsh::plugin
