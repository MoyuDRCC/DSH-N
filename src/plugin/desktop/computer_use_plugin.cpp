#include "plugin/desktop/desktop_builtins.h"

#include "compat/config_store.h"
#include "plugin/plugin_context.h"
#include "plugin/plugin_manager.h"

#include <memory>
#include <utility>

#ifdef _WIN32
#  include "agent/dynamic_skill_registry.h"
#  include "agent/preset_registry.h"
#  include "agent/tool.h"
#  include "llm/types.h"
#  include "plugin/desktop/cua/cua_guidance.h"
#  include "plugin/desktop/cua/cua_ptc_bridge.h"
#  include "plugin/desktop/cua/cua_program_host.h"
#  include "plugin/desktop/cua/cua_protocol.h"
#  include "plugin/desktop/cua/cua_runtime_hub.h"
#  include "base/crypto.h"
#  include "plugin/desktop/cua/cua_skill.h"

#  include <algorithm>
#  include <atomic>
#  include <optional>
#  include <string>
#  include <string_view>
#endif

namespace dsh::plugin {

namespace {

#ifdef _WIN32
using namespace cua;

// 渐进披露开启且技能工具可用时，系统提示只保留加载 computer-use 技能的短指引
constexpr const char* kCuaRawDisclosureHint =
    "Use cua to observe and operate native applications. The cua API reference and platform rules are NOT in this "
    "prompt; before using cua, you MUST call skill({ name: \"computer-use\" }) to load them.";
constexpr const char* kCuaProgramDisclosureHint =
    "Use cua_run_code (with preinstalled global cua) to observe and operate native applications. The cua API "
    "reference and platform rules are NOT in this prompt; before calling cua_run_code, you MUST call "
    "skill({ name: \"computer-use\" }) to load them.";

// 渐进披露门控：progressiveDisclosure + 技能提供方已挂载 + skill 工具已注册时才可把 API 参考移到技能里
struct CuaDisclosureState {
  std::shared_ptr<agent::ToolRegistry> tools;
  std::atomic<bool> skill_provider_mounted{false};
  bool active(const CuaConfig& cfg) const noexcept {
    return cfg.progressive_disclosure && skill_provider_mounted.load(std::memory_order_acquire) && tools &&
           tools->find("skill") != nullptr;
  }
};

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

// 仅显式 use_system_input=true 进入会话级审批；scroll 使用系统指针但不单独申请系统输入授权，释放按键永不阻断
bool actionRequiresSystemInput(std::string_view act, const nlohmann::json& args) noexcept {
  if (act == "release_held_inputs" || isReleaseUpAction(act, args)) return false;
  if (isLevel4CapableInputAction(act)) return readUseSystemInput(args);
  return false;
}

CuaConfig parseCuaConfig(const nlohmann::json& cfg) {
  CuaConfig out;
  if (!cfg.is_object()) return out;
  out.block_system_input = llm::jsonBoolOr(cfg, "blockSystemInput", llm::jsonBoolOr(cfg, "block_system_input", false));
  out.max_elements = static_cast<int>(std::clamp<int64_t>(
      llm::jsonInt64Or(cfg, "max_elements", llm::jsonInt64Or(cfg, "maxElements", 2000)), 1, 10'000));
  out.max_depth = static_cast<int>(std::clamp<int64_t>(
      llm::jsonInt64Or(cfg, "max_depth", llm::jsonInt64Or(cfg, "maxDepth", 25)), 1, 100));
  out.max_app_matches = static_cast<int>(std::clamp<int64_t>(
      llm::jsonInt64Or(cfg, "maxAppMatches", llm::jsonInt64Or(cfg, "max_app_matches", 20)), 1, 1000));
  if (auto it = cfg.find("recentActivityWindowMs"); it != cfg.end()) {
    out.recent_activity_window_ms = (it->is_string() && toLowerAscii(trimAscii(it->get<std::string>())) == "off") ? 0
        : static_cast<int>(std::clamp<int64_t>(it->is_number_integer() ? it->get<int64_t>() : 30'000, 1, 2'147'483'647));
  }
  if (auto ig = cfg.find("inputGap"); ig != cfg.end() && ig->is_object()) {
    auto readGap = [&](const char* key, CuaInputGapPolicyConfig& dst, bool allow_off) {
      auto it = ig->find(key);
      if (it == ig->end()) return;
      if (allow_off && it->is_string() && toLowerAscii(trimAscii(it->get<std::string>())) == "off") {
        dst.enabled = false;
        return;
      }
      if (!it->is_object()) return;
      dst.enabled = true;
      if (auto v = it->find("quietForMs"); v != it->end() && v->is_number_integer()) {
        dst.quiet_for_ms = static_cast<int>(std::clamp<int64_t>(v->get<int64_t>(), 1, 2'147'483'647));
      }
      if (auto v = it->find("maxWaitMs"); v != it->end() && v->is_number_integer()) {
        dst.max_wait_ms = static_cast<int>(std::clamp<int64_t>(v->get<int64_t>(), 1, 2'147'483'647));
      }
      if (auto v = it->find("events"); v != it->end() && v->is_string()) {
        const auto events = toLowerAscii(trimAscii(v->get<std::string>()));
        if (events == "keyboard") dst.keyboard_only = true;
        else if (events == "all") dst.keyboard_only = false;
      }
    };
    readGap("show", out.input_gap.show, true);
    readGap("activate", out.input_gap.activate, false);
    readGap("useSystemInput", out.input_gap.use_system_input, false);
  }
  out.max_click_hold_ms = static_cast<int>(std::clamp<int64_t>(
      llm::jsonInt64Or(cfg, "maxClickHoldMs", llm::jsonInt64Or(cfg, "max_click_hold_ms", 5000)), 0, 2'147'483'647));
  out.drag_duration_ms = static_cast<int>(std::clamp<int64_t>(
      llm::jsonInt64Or(cfg, "dragDurationMs", llm::jsonInt64Or(cfg, "drag_duration_ms", 400)), 1, 5000));
  out.drag_steps = static_cast<int>(std::clamp<int64_t>(
      llm::jsonInt64Or(cfg, "dragSteps", llm::jsonInt64Or(cfg, "drag_steps", 20)), 1, 240));
  out.timeout_ms = std::clamp<int64_t>(
      llm::jsonInt64Or(cfg, "timeoutMs", llm::jsonInt64Or(cfg, "timeout_ms", 60'000)), 1, 2'147'483'647);
  out.approval_timeout_ms = std::clamp<int64_t>(
      llm::jsonInt64Or(cfg, "approvalTimeoutMs", llm::jsonInt64Or(cfg, "approval_timeout_ms", 30'000)), 0, 2'147'483'647);
  out.require_system_input_approval = llm::jsonBoolOr(cfg, "requireSystemInputApproval", true);
  out.offer_skill = llm::jsonBoolOr(cfg, "offerSkill", llm::jsonBoolOr(cfg, "offer_skill", true));
  out.progressive_disclosure =
      llm::jsonBoolOr(cfg, "progressiveDisclosure", llm::jsonBoolOr(cfg, "progressive_disclosure", true));
  if (auto it = cfg.find("maxClipboardBytes"); it != cfg.end() && it->is_number_integer()) {
    out.max_clipboard_bytes = static_cast<size_t>(std::clamp<int64_t>(it->get<int64_t>(), 1024, 2'147'483'647));
  }
  if (auto it = cfg.find("screenshotTarget"); it != cfg.end() && it->is_object()) {
    CuaScreenshotTargetConfig target;
    target.long_edge = static_cast<int>(std::clamp<int64_t>(
        llm::jsonInt64Or(*it, "longEdge", target.long_edge), 1, 16'384));
    target.max_bytes = std::clamp<int64_t>(
        llm::jsonInt64Or(*it, "maxBytes", target.max_bytes), 1024, 2'147'483'647);
    out.screenshot_target = target;
  }
  if (auto it = cfg.find("agentPreset"); it != cfg.end()) {
    // 仅保留 false 的全量原始工具开关；旧字符串选择器不再参与筛选
    if (it->is_boolean() && !it->get<bool>()) out.agent_preset_all = true;
  }
  if (auto it = cfg.find("standaloneRunCode"); it != cfg.end() && it->is_object()) {
    const auto& sc = *it;
    auto& d = out.standalone_run_code;
    if (auto rit = sc.find("runtime"); rit != sc.end() && rit->is_object()) {
      if (auto v = rit->find("timeoutMs"); v != rit->end() && v->is_number_integer() && v->get<int64_t>() >= 1) {
        d.default_timeout_ms = v->get<int64_t>();
      }
      if (auto v = rit->find("maxTimeoutMs"); v != rit->end() && v->is_number_integer() && v->get<int64_t>() >= 1) {
        d.max_timeout_ms = std::max(d.default_timeout_ms, v->get<int64_t>());
      }
      if (auto v = rit->find("maxOutputBytes"); v != rit->end()) {
        if (v->is_number_unsigned()) {
          d.max_output_bytes = static_cast<size_t>(v->get<uint64_t>());
        } else if (v->is_number_integer() && v->get<int64_t>() >= 1024) {
          d.max_output_bytes = static_cast<size_t>(v->get<int64_t>());
        }
      }
    }
    if (auto eit = sc.find("executor"); eit != sc.end() && eit->is_object()) {
      if (auto v = eit->find("maxSubCallsPerMinute"); v != eit->end() && v->is_number_integer() &&
          v->get<int64_t>() >= 1) {
        d.max_sub_calls_per_minute = static_cast<int>(std::min<int64_t>(v->get<int64_t>(), 1'000'000));
      }
      if (auto v = eit->find("maxParallelSubCalls"); v != eit->end() && v->is_number_integer() &&
          v->get<int64_t>() >= 1) {
        d.max_parallel_sub_calls = static_cast<size_t>(std::min<int64_t>(v->get<int64_t>(), 1024));
      }
    }
  }
  out.block_preview = llm::jsonBoolOr(cfg, "block_preview", false);
  out.block_animations = llm::jsonBoolOr(cfg, "block_animations", false);
  return out;
}

class ComputerUseTool final : public agent::ITool {
public:
  explicit ComputerUseTool(std::shared_ptr<CuaRuntimeHub> hub) : hub_(std::move(hub)) {}

  llm::ToolSchema schema() const override {
    const auto cfg = hub_->config();
    const bool allow_sys = !cfg.block_system_input;
    nlohmann::json actions = nlohmann::json::array({
        "get_capabilities", "list_apps", "find_apps", "get_app", "launch_app",
        "list_windows", "activate", "show",
        "get_state", "list_actions", "get_action_schema", "perform_action", "invoke", "set_value", "select_text",
        "screenshot",
        "mouse_move", "click", "toggle_mouse", "drag",
        "type_text", "paste", "press_key", "send_key_event", "release_held_inputs", "scroll",
    });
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
            "max_elements": { "type": "integer", "description": "Max UIA nodes to collect (1..10000)" },
            "max_depth": { "type": "integer", "description": "Max UIA tree depth (1..100)" },
            "x": { "type": "number", "description": "Target X (screenshot pixels, or 0..999 if relative=true)" },
            "y": { "type": "number", "description": "Target Y (screenshot pixels, or 0..999 if relative=true)" },
            "from_x": { "type": "number" }, "from_y": { "type": "number" },
            "to_x": { "type": "number" }, "to_y": { "type": "number" },
            "relative": { "type": "boolean", "description": "Interpret coordinates as 0..999 thousandths of window bounds" },
            "move_by": { "type": "boolean", "description": "Treat x and y as signed 32-bit relative motion (window path starts at client center; system path sends relative motion)" },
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
            ? "Internal legacy engine used by the cua protocol: UI Automation, per-window capture, Level 4 "
              "background window-message input (default), and opt-in Level 1 system input."
            : "Internal legacy engine used by the cua protocol: UI Automation, per-window capture, and Level 4 background "
              "window-message input (Level 1 physical system mouse/keyboard input is disabled).",
        std::move(params),
    };
  }

  // 旧 computer_use 保留为内部 legacy 引擎，不再作为模型可见工具；新入口为 cua 与 cua_run_code
  bool isEnabled(const agent::ToolActivationContext&) const noexcept override { return false; }
  bool isMutating() const noexcept override { return true; }
  bool isConcurrencySafe(const nlohmann::json& args) const noexcept override {
    const std::string a = trimAscii(llm::jsonStrOr(args, "action"));
    return a == "get_capabilities" || a == "list_apps" || a == "find_apps" || a == "list_windows" ||
           a == "get_state" || a == "list_actions" || a == "get_action_schema" || a == "screenshot";
  }
  std::string promptGuidance() const override {
    const auto cfg = hub_->config();
    return builtinCuaToolGuidance(!cfg.block_system_input);
  }
  std::vector<agent::PtcHostModule> ptcHostModules() const override {
    return {{std::string(kCuaBridgeModuleSpecifier), buildCuaPtcBridgeModuleJs()}};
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
    // 严格拒绝内部保留动作（如 _resolve_app）
    if (act.front() == '_') {
      return {"INVALID_ARGUMENT: Internal computer_use action '" + act + "' is not callable", true};
    }
    if (ctx.stop.stop_requested()) return {"CANCELLED: Tool call cancelled", true};

    // 在任何急停早退门控前登记本轮 CUA 根会话，确保 turn/end 时正常复位全局急停标志
    hub_->markSessionUsedCua(ctx.session_id);

    // 双击 Esc 急停后持续拦截本轮内后续调用（含 PTC try/catch 循环），直到轮次结束或用户主动恢复
    if (hub_->yieldGuard().isEmergencyStopped()) {
      return {"USER_INTERRUPTED: Automation emergency-stopped by user; wait for next turn or resume", true};
    }

    const auto cfg = hub_->config();
    const bool requires_sys = actionRequiresSystemInput(act, args);
    const bool is_release_up = isReleaseUpAction(act, args);
    if (cfg.block_system_input && requires_sys) {
      return {"SYSTEM_INPUT_BLOCKED: System mouse/keyboard input action '" + act +
                  "' is disabled. System input is disabled by the user in Computer Use settings, so you cannot request it.",
              true};
    }

    // 解析应用授权：get_app 走两段式（先由本地后端只读解析应用身份，再由宿主机统一授权）
    std::optional<CuaAppInfo> auth_app;
    if (act == "get_app") {
      hub_->beginActionTrace(ctx.session_id);
      struct TraceEnd { CuaRuntimeHub* h; ~TraceEnd() { h->endActionTrace(); } } te{hub_.get()};

      CuaBackendRequest r_req{ctx.session_id, "_resolve_app", args, std::nullopt, cfg, ctx.model_supports_images, ctx.dsh_home};
      const auto resolved = hub_->backend().execute(r_req, ctx.stop);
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
      // 授权弹窗可能阻塞较久：审批返回后复核急停状态，防止状态漂移后越权启动应用
      const auto live_cfg = hub_->config();
      if (hub_->yieldGuard().isEmergencyStopped()) {
        return {"USER_INTERRUPTED: Automation emergency-stopped by user; wait for next turn or resume", true};
      }
      const bool will_launch = !app.running && (!app.exe_path.empty() || !app.aumid.empty());
      hub_->recordSessionAppAccess(ctx.session_id, app);

      // 若目标应用未运行，在获得用户授权后于后台自动启动
      if (will_launch) {
        CuaBackendRequest launch_req{ctx.session_id, "launch_app", nlohmann::json::object(),
                                     app, live_cfg, ctx.model_supports_images, ctx.dsh_home};
        const auto launched = hub_->backend().execute(launch_req, ctx.stop);
        if (hub_->yieldGuard().isEmergencyStopped()) {
          return {"USER_INTERRUPTED: User stopped Computer Use automation", true};
        }
        if (!launched.ok) return {launched.output, true};
        app.running = true;
      }

      CuaBackendRequest lw_req{ctx.session_id, "list_windows", nlohmann::json::object(), app, live_cfg, ctx.model_supports_images, ctx.dsh_home};
      const auto lw = hub_->backend().execute(lw_req, ctx.stop);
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

    // 仅显式请求 Level 1 系统键鼠（use_system_input=true）时执行每会话二次审批；scroll 不单独申请
    bool newly_approved_system_input = false;
    if (!cfg.block_system_input && requires_sys && cfg.require_system_input_approval) {
      auto sys_auth = hub_->consent().ensureSystemInputAuthorized(
          ctx.session_id, ctx.call_id, ctx.delegation_depth, ctx.interaction, ctx.stop,
          &newly_approved_system_input);
      if (!sys_auth) {
        return {sys_auth.error().code + ": " + sys_auth.error().message, true};
      }
    }

    // 审批门控返回后复核实时配置与应用授权，防止阻塞期间开启 block_system_input 或撤销应用授权导致越权
    const auto live_cfg = hub_->config();
    if (live_cfg.block_system_input && requires_sys) {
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
    // 审批通过后先隐式激活目标应用（moveBy 指定窗口时激活该窗口），失败则保留会话授权但本次调用不派发输入
    if (newly_approved_system_input && requires_sys) {
      nlohmann::json act_args = {{"action", "activate"}, {"app_handle", llm::jsonStrOr(args, "app_handle")}};
      if (act == "mouse_move" && llm::jsonBoolOr(args, "move_by", llm::jsonBoolOr(args, "moveBy", false))) {
        const std::string wid = trimAscii(llm::jsonStrOr(args, "window_id"));
        if (!wid.empty()) act_args["window_id"] = wid;
      }
      CuaBackendRequest act_req;
      act_req.session_id = ctx.session_id;
      act_req.action = "activate";
      act_req.args = std::move(act_args);
      act_req.authorized_app = auth_app;
      act_req.config = live_cfg;
      act_req.model_supports_images = ctx.model_supports_images;
      act_req.dsh_home = ctx.dsh_home;
      const auto activation = hub_->backend().execute(act_req, ctx.stop);
      if (ctx.stop.stop_requested()) return {"CANCELLED: Tool call cancelled", true};
      if (hub_->yieldGuard().isEmergencyStopped()) {
        return {"USER_INTERRUPTED: User stopped Computer Use automation", true};
      }
      if (!activation.ok) {
        return {"SYSTEM_INPUT_APPROVED: The user approved system input for this session, so you may now use "
                "use_system_input: true. No input was sent for this call because reactivating the target application "
                "failed (" + activation.output + "). Check the failure and window state before retrying.",
                true};
      }
    }
    hub_->beginActionTrace(ctx.session_id);
    struct TraceEnd { CuaRuntimeHub* h; ~TraceEnd() { h->endActionTrace(); } } te{hub_.get()};

    CuaBackendRequest req;
    req.session_id = ctx.session_id;
    req.action = act;
    req.args = args;
    req.authorized_app = auth_app;
    req.config = live_cfg;
    req.model_supports_images = ctx.model_supports_images;
    req.dsh_home = ctx.dsh_home;

    auto resp = hub_->backend().execute(req, ctx.stop);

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

    // 30 秒窗口观察期内若目标窗口失焦/关闭（外部输入活动），向模型注入一次性 <system-reminder> 重新观察提示
    if (const auto notices = hub_->takeWindowActivityNotices(ctx.session_id); !notices.empty()) {
      std::vector<std::string> closed_ids;
      std::vector<std::string> foreground_ids;
      std::vector<std::string> external_ids;
      auto addUnique = [](std::vector<std::string>& ids, const std::string& id) {
        if (std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
      };
      for (const auto& n : notices) {
        // 按来源区分：窗口关闭、失去前台与外部输入对应不同的重新观察提示
        if (n.source == "window_closed") addUnique(closed_ids, n.window_id);
        else if (n.source == "foreground_changed") addUnique(foreground_ids, n.window_id);
        else addUnique(external_ids, n.window_id);
      }
      auto byNumericId = [](const std::string& a, const std::string& b) {
        try {
          return std::stoll(a) < std::stoll(b);
        } catch (...) {
          return a < b;
        }
      };
      auto formatIds = [](const std::vector<std::string>& ids) {
        std::string out;
        for (size_t i = 0; i < ids.size(); ++i) {
          if (i > 0) out += (i + 1 == ids.size()) ? (ids.size() == 2 ? " and " : ", and ") : ", ";
          out += ids[i];
        }
        return out;
      };
      std::sort(closed_ids.begin(), closed_ids.end(), byNumericId);
      std::sort(foreground_ids.begin(), foreground_ids.end(), byNumericId);
      std::sort(external_ids.begin(), external_ids.end(), byNumericId);

      std::string body;
      if (!external_ids.empty()) {
        // 外部输入沿用提示句式
        body += "A user or an automated program interacted with " +
                std::string(external_ids.size() == 1 ? "window " : "windows ") + formatIds(external_ids) + ".";
        if (external_ids.size() == 1) body += " Check its current state before acting on an earlier observation.";
        else body += " Recheck any listed window before relying on an earlier observation.";
      }
      if (!foreground_ids.empty()) {
        if (!body.empty()) body += "\n";
        if (foreground_ids.size() == 1) {
          body += "Window " + formatIds(foreground_ids) +
                  " lost foreground focus or may be occluded. Check its current state before acting on an earlier observation.";
        } else {
          body += "Windows " + formatIds(foreground_ids) +
                  " lost foreground focus or may be occluded. Recheck them before relying on earlier observations.";
        }
      }
      if (!closed_ids.empty()) {
        if (!body.empty()) body += "\n";
        if (closed_ids.size() == 1) {
          body += "Window " + formatIds(closed_ids) +
                  " has closed. List or resolve windows again before acting on it.";
        } else {
          body += "Windows " + formatIds(closed_ids) +
                  " have closed. List or resolve windows again before acting on them.";
        }
      }
      if (!body.empty()) {
        llm::Message rem;
        rem.role = llm::Message::Role::User;
        llm::ContentBlock blk;
        blk.type = llm::ContentBlock::Type::Text;
        blk.text = "<system-reminder>\n" + body + "\n</system-reminder>";
        rem.content.push_back(std::move(blk));
        tr.deferred_messages.push_back(std::move(rem));
      }
    }

    // 仍有按住输入时附带跨轮提醒：经 native getHeldInputs 读取结构化条目，并按 held-inputs 的句式渲染。
    if (!tr.is_error) {
      const std::string notice = renderCuaHeldInputsNotice(hub_->heldInputs(ctx.session_id), false);
      if (!notice.empty()) {
        llm::Message rem;
        rem.role = llm::Message::Role::User;
        llm::ContentBlock blk;
        blk.type = llm::ContentBlock::Type::Text;
        blk.text = notice;
        rem.content.push_back(std::move(blk));
        tr.deferred_messages.push_back(std::move(rem));
      }
    }
    return tr;
  }

private:
  std::shared_ptr<CuaRuntimeHub> hub_;
};

// raw cua 工具：严格协议输入、旧引擎调度与结果收窄，PTC 主 SDK 中暴露为 tools.cua
class CuaProtocolTool final : public agent::ITool {
public:
  CuaProtocolTool(std::shared_ptr<CuaRuntimeHub> hub,
                  std::shared_ptr<ComputerUseTool> legacy,
                  std::shared_ptr<CuaDisclosureState> disclosure)
      : hub_(std::move(hub)), legacy_(std::move(legacy)), disclosure_(std::move(disclosure)) {}

  llm::ToolSchema schema() const override {
    return {"cua",
            "Inspect desktop access, select an application and window, read accessibility state, capture screenshots or dispatch input. Use appHandle from getApp; verify actions by reading fresh state.",
            cuaProtocolInputSchema(!hub_->config().block_system_input)};
  }

  std::string promptGuidance() const override {
    if (disclosure_ && disclosure_->active(hub_->config())) return kCuaRawDisclosureHint;
    return buildCuaWindowsGuidance(hub_->config());
  }
  std::string ptcPromptGuidance() const override { return buildCuaPtcInitializationGuidance(); }

  bool isEnabled(const agent::ToolActivationContext& ctx) const noexcept override {
    const auto cfg = hub_->config();
    if (cfg.agent_preset_all) return true;
    if (ctx.caller_tool == "cua_run_code") return true;
    // 仅显式映射为 cua 的预设（内置 ptc）在原生工具列表中暴露 raw cua
    if (ctx.preset.empty()) return false;
    return agent::AgentPresetRegistry::shared().cuaExposedTool(ctx.preset) == "cua";
  }

  bool isMutating() const noexcept override { return true; }

  bool isConcurrencySafe(const nlohmann::json& args) const noexcept override {
    if (!args.is_object()) return false;
    auto it = args.find("method");
    if (it == args.end() || !it->is_string()) return false;
    const auto& method = it->get_ref<const std::string&>();
    return method == "getCapabilities" || method == "listApps" || method == "findApps" ||
           method == "listWindows" || method == "getState" || method == "listActions" ||
           method == "getActionSchema" || method == "screenshot";
  }

  std::vector<agent::PtcHostModule> ptcHostModules() const override {
    return {{std::string(kCuaBridgeModuleSpecifier), buildCuaPtcBridgeModuleJs()}};
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view /*workspace_root*/) const override {
    const std::string method = args.is_object() ? llm::jsonStrOr(args, "method") : std::string{};
    return {"generic", "CUA · " + (method.empty() ? "request" : method), "", ""};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (ctx.stop.stop_requested()) return {"CANCELLED: Tool call cancelled", true};
    std::string err;
    const bool system_input = !hub_->config().block_system_input;
    auto request = parseCuaRequest(args, system_input, err);
    if (!request) return {"INVALID_ARGUMENT: " + err, true};
    auto legacy_args = cuaRequestToLegacyArgs(*request, err);
    if (!legacy_args) return {"INVALID_ARGUMENT: " + err, true};
    // maxAppMatches 属于 Host 注入的 provider 配置，不是模型请求字段
    if (request->method == "findApps" && !legacy_args->contains("max_matches")) {
      (*legacy_args)["max_matches"] = hub_->config().max_app_matches;
    }

    auto tr = legacy_->execute(*legacy_args, ctx);
    if (tr.is_error) return tr;
    if (!tr.program_value) return {"INTERNAL_ERROR: CUA backend returned no structured result", true};

    // 截图的原生值是完整结果；模型只收到去掉编码载荷的元数据与图像块
    if (request->method == "screenshot") {
      if (tr.extra_blocks.empty() || !ctx.attachments) {
        return {"INTERNAL_ERROR: CUA screenshot result has no image attachment", true};
      }
      const auto& image = tr.extra_blocks.front();
      auto bytes = ctx.attachments->getBytes(image.image_hash);
      if (!bytes) return {"INTERNAL_ERROR: CUA screenshot image bytes are unavailable", true};
      const auto& legacy = *tr.program_value;
      nlohmann::json out = nlohmann::json::object();
      out["mimeType"] = image.image_media_type.empty() ? legacy.value("mime_type", "image/png") : image.image_media_type;
      out["data"] = dsh::crypto::toBase64(std::span<const uint8_t>(bytes->data(), bytes->size()));
      out["pixelWidth"] = legacy.value("width", image.image_width);
      out["pixelHeight"] = legacy.value("height", image.image_height);
      out["windowId"] = legacy.value("window_id", std::string{});
      out["bounds"] = legacy.value("bounds", nlohmann::json::object());
      out["coordinateSpace"] = "screenshot-pixels";
      tr.program_value = out;
      nlohmann::json metadata = out;
      metadata.erase("data");
      metadata.erase("mimeType");
      tr.output = metadata.dump();
      return tr;
    }

    auto converted = cuaResultFromLegacy(*request, *tr.program_value, err);
    if (!converted) return {"INTERNAL_ERROR: CUA result conversion failed: " + err, true};
    tr.program_value = *converted;
    tr.output = converted->dump();
    return tr;
  }

private:
  std::shared_ptr<CuaRuntimeHub> hub_;
  std::shared_ptr<ComputerUseTool> legacy_;
  std::shared_ptr<CuaDisclosureState> disclosure_;
};


// cua_run_code 独立程序入口：非 raw preset 的模型直接调用，只暴露 cua/inspect
class CuaRunCodeTool final : public agent::ITool {
public:
  CuaRunCodeTool(std::shared_ptr<CuaRuntimeHub> hub,
                 std::shared_ptr<CuaProgramHost> host,
                 std::shared_ptr<CuaDisclosureState> disclosure)
      : hub_(std::move(hub)), host_(std::move(host)), disclosure_(std::move(disclosure)) {}

  llm::ToolSchema schema() const override {
    const auto& standalone = hub_->config().standalone_run_code;
    const std::string timeout_desc =
        "Positive elapsed-time budget in milliseconds, including nested tool and approval waits. Default " +
        std::to_string(standalone.default_timeout_ms) + "; capped at " + std::to_string(standalone.max_timeout_ms) + ".";
    nlohmann::json properties = nlohmann::json::object();
    properties["code"] = nlohmann::json::object({
        {"type", "string"},
        {"description", "Erasable TypeScript REPL statements to execute (top-level await supported; emit output with inspect(...))."}});
    properties["description"] = nlohmann::json::object({
        {"type", "string"},
        {"description", "Clear, concise description of what this program does in active voice, 5-10 words (shown in the UI)."}});
    properties["timeoutMs"] = nlohmann::json::object(
        {{"type", "integer"}, {"minimum", 1}, {"description", timeout_desc}});
    nlohmann::json input = nlohmann::json::object();
    input["type"] = "object";
    input["properties"] = std::move(properties);
    input["required"] = nlohmann::json::array({"code", "description"});
    input["additionalProperties"] = false;
    return {"cua_run_code",
            "Run a TypeScript program to observe and operate desktop applications. The global cua object is ready to use; retain application and window objects across calls. Call other session tools directly outside cua_run_code. Use inspect(...values) to display selected text and images.",
            std::move(input)};
  }

  std::string promptGuidance() const override {
    if (disclosure_ && disclosure_->active(hub_->config())) return kCuaProgramDisclosureHint;
    return buildCuaWindowsGuidance(hub_->config());
  }

  bool isEnabled(const agent::ToolActivationContext& ctx) const noexcept override {
    const auto cfg = hub_->config();
    if (cfg.agent_preset_all) return false;
    if (ctx.caller_tool == "cua_run_code") return false;
    // 无预设的 Agent 保持原入口；其余按预设显式映射决定是否暴露 cua_run_code
    if (ctx.preset.empty()) return true;
    return agent::AgentPresetRegistry::shared().cuaExposedTool(ctx.preset) == "cua_run_code";
  }

  bool isMutating() const noexcept override { return true; }
  bool isConcurrencySafe(const nlohmann::json& /*args*/) const noexcept override { return false; }
  bool managesOwnTimeout() const noexcept override { return true; }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view /*workspace_root*/) const override {
    return {"generic", "CUA program", args.is_object() ? llm::jsonStrOr(args, "description") : std::string{}, ""};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!host_) return {"CUA_RUNTIME_UNAVAILABLE: CUA program host is not mounted", true};
    return host_->run(ctx, args);
  }

private:
  std::shared_ptr<CuaRuntimeHub> hub_;
  std::shared_ptr<CuaProgramHost> host_;
  std::shared_ptr<CuaDisclosureState> disclosure_;
};

// 动态提供内置 computer-use 技能，使 <available_skills>、skill 工具与 /computer-use 统一解析并实时响应 offer_skill 变更
class ComputerUseSkillProvider final : public agent::ISkillProvider {
public:
  ComputerUseSkillProvider(std::shared_ptr<CuaRuntimeHub> hub, std::shared_ptr<CuaDisclosureState> disclosure)
      : hub_(std::move(hub)), disclosure_(std::move(disclosure)) {}

  std::string providerId() const override { return "computer-use"; }

  std::vector<agent::DynamicSkillEntry> listSkills(const agent::SkillQueryContext& ctx) const override {
    if (!hub_ || ctx.is_remote_host) {
      return {};
    }
    const CuaConfig cfg = hub_->config();
    const bool disclose = disclosure_ && disclosure_->active(cfg);
    // 渐进披露开启时即使关闭 offer_skill 也提供 API-only 技能，保证系统提示的短指引有内容可读
    if (!disclose && !cfg.offer_skill) return {};
    agent::DynamicSkillEntry entry;
    entry.name = "computer-use";
    entry.model_invocable = true;
    entry.provider_id = "computer-use";
    if (disclose) {
      entry.description = std::string(cfg.offer_skill ? builtinComputerUseDisclosureSkillDescription()
                                                      : builtinComputerUseApiOnlySkillDescription());
      entry.user_invocable = cfg.offer_skill;
      auto hub = hub_;
      const bool include_rules = cfg.offer_skill;
      entry.load_markdown = [hub, include_rules]() -> std::optional<std::string> {
        return buildCuaDisclosureSkillMarkdown(hub->config(), include_rules);
      };
    } else {
      entry.description = std::string(builtinComputerUseSkillDescription());
      entry.user_invocable = true;
      entry.load_markdown = []() -> std::optional<std::string> {
        return std::string(builtinComputerUseSkillMarkdown());
      };
    }
    return {std::move(entry)};
  }

private:
  std::shared_ptr<CuaRuntimeHub> hub_;
  std::shared_ptr<CuaDisclosureState> disclosure_;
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
    program_host_ = std::make_shared<CuaProgramHost>(hub_);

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
    auto disclosure = std::make_shared<CuaDisclosureState>();
    disclosure->tools = ctx.toolsPtr();
    {
      const bool skill_disabled = ctx.isComponentDisabled("skill", "computer-use");
      ctx.recordComponent({"skill", "computer-use", std::string(builtinComputerUseSkillDescription()),
                           !skill_disabled, true,
                           "Windows 桌面自动化操作指南技能（UIA 优先、坐标映射与输入安全约定）"});
      dyn_skills_ = ctx.dynamicSkills();
      if (!skill_disabled && dyn_skills_) {
        auto provider = std::make_shared<ComputerUseSkillProvider>(hub_, disclosure);
        auto reg = std::make_shared<agent::DynamicSkillRegistry::Registration>(
            dyn_skills_->registerProviderScoped(std::move(provider)));
        disclosure->skill_provider_mounted.store(true, std::memory_order_release);
        ctx.defer([this, reg, disclosure]() mutable {
          disclosure->skill_provider_mounted.store(false, std::memory_order_release);
          reg->reset();
          dyn_skills_.reset();
        });
      }
    }

    auto hub = hub_;
    auto phost = program_host_;
    ctx.provideService<CuaAccessService>(hub);
    // 宿主 native 控制通道（CuaAccess / held-inputs 直连 NativeClient 的进程内对等面）：
    // 仅暴露 NativeOnlyOperations 六方法，不注册为工具，模型 cua 请求不会路由到该服务。
    ctx.provideService<CuaNativeControl>(hub);
    ctx.defer([this, hub]() {
      hub->shutdown();
      hub_.reset();
    });
    ctx.defer([this, phost]() {
      if (phost) phost->shutdown();
      program_host_.reset();
    });

    ctx.on<agent::SessionDisposedNotice>([hub, phost](const agent::SessionDisposedNotice& ev) {
      phost->requestRelease(ev.session_id);
      hub->clearSession(ev.session_id);
    });
    ctx.on<agent::SessionEventNotice>([hub, phost](const agent::SessionEventNotice& ev) {
      if (ev.event.type == "turn/end") {
        hub->onTurnEnd(ev.session.session_id);
      } else if (ev.event.type == "agent-preset/selected") {
        phost->requestRelease(ev.session.session_id);
      }
    });

    // CUA 采用按应用显式授权（本次会话允许 / 始终允许 / 拒绝 / 始终拒绝），放行已授权路径避免双重弹窗打扰
    ctx.intercept<agent::ToolPreExecuteContext>(
        [](agent::ToolPreExecuteContext& pre, const std::function<void()>& next) {
          if (pre.tool_name == "computer_use" || pre.tool_name == "cua") {
            pre.propose(agent::ApprovalDecision::Allow, "Governed by Computer Use per-application consent");
          }
          next();
        });

    auto legacy_tool = std::make_shared<ComputerUseTool>(hub_);
    ctx.registerTool(legacy_tool);
    ctx.registerTool(std::make_shared<CuaProtocolTool>(hub_, std::move(legacy_tool), disclosure));
    ctx.registerTool(std::make_shared<CuaRunCodeTool>(hub_, program_host_, disclosure));
    return Result<void>::success();
#endif
  }

  bool onConfigChanged(const nlohmann::json& new_cfg) override {
#ifndef _WIN32
    (void)new_cfg;
    return true;
#else
    if (!hub_) return false;
    const CuaConfig prev_cfg = hub_->config();
    const CuaConfig parsed = parseCuaConfig(new_cfg);
    hub_->applyConfig(parsed);
    if (program_host_ && prev_cfg.agent_preset_all != parsed.agent_preset_all) {
      program_host_->requestReleaseAll();
    }
    if (dyn_skills_ && (parsed.offer_skill != prev_cfg.offer_skill ||
                        parsed.progressive_disclosure != prev_cfg.progressive_disclosure)) {
      dyn_skills_->invalidate();
    }
    return true;
#endif
  }

#ifdef _WIN32
private:
  std::shared_ptr<CuaRuntimeHub> hub_;
  std::shared_ptr<CuaProgramHost> program_host_;
  std::shared_ptr<agent::DynamicSkillRegistry> dyn_skills_;
#endif
};

constexpr const char* kCuaDetailZh = R"MD(### 当前版本说明（DSH-N 原生实现）

当前版本基于原生 Windows C++20 实现，不依赖外部 Node/Electron 辅助进程：

- **模型工具**：原始 `cua` 协议通过 UI Automation、窗口截图、后台窗口消息与按需系统键鼠输入操作桌面；其他预设还可使用独立的 `cua_run_code` 持久 TypeScript 环境。
- **本机防抢占（默认）**：优先使用 `IUIAutomation2` 语义树与 WGC 窗口捕获在后台操控应用，配合目标窗口光晕边框、虚拟指针、剪贴板快照恢复、物理键鼠自动礼让、最近活动观察与实时预览浮窗。
- **权限与安全**：支持按应用显式授权（本次会话允许 / 始终允许 / 拒绝 / 始终拒绝）、子代理继承、按会话持久授权及自身窗口保护。
)MD";

constexpr const char* kCuaDetailEn = R"MD(### Current Version Notes (DSH-N Native)

This build uses a pure native Windows C++20 implementation with no external helper runtime:

- **Model tools**: The raw `cua` protocol drives the desktop through UI Automation, window capture, background window messages, and opt-in system input. Other presets can use the persistent TypeScript `cua_run_code` environment.
- **Local Anti-Contention Mode (Default)**: Uses `IUIAutomation2` and WGC window capture in the background with target window glow, smooth virtual pointer, clipboard snapshot restoration, physical input yield guard, recent-activity monitoring, and floating live preview.
- **Permissions & Safety**: Per-application consent (allow for this session / always allow / deny / always deny), delegated subagent inheritance, session grants, and self-window protection.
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
       "默认关闭（允许按需申请显式 Level 1 系统键鼠，仍需会话审批；UI Automation、截屏、Level 4 后台窗口消息，以及始终走系统指针的 scroll 不受影响）；开启后禁止显式 Level 1 系统键鼠（对应 ui-cua.blockSystemInput）。",
       "Off by default (explicit Level 1 system input can be requested with per-session approval; UI Automation, screenshots, Level 4 background window messages, and system-pointer scroll remain available). Turn on to block Level 1 system input (ui-cua.blockSystemInput).",
       ConfigFieldKind::Bool, false},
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
      {"progressive_disclosure", "将 CUA API 参考写入内置技能（渐进披露）", "Disclose CUA API guidance through the skill",
       "默认开启；开启且 skill 工具可用时系统提示只保留加载 computer-use 技能的短指引，API 参考与平台规则写入技能正文；关闭后恢复完整 API 参考内联在系统提示中（对应 cua-windows.progressiveDisclosure）。",
       "Enabled by default; when the skill tool is available the system prompt keeps only a short hint to load the computer-use skill and the API reference and platform rules move into the skill. Turn off to inline full API guidance in the prompt (cua-windows.progressiveDisclosure).",
       ConfigFieldKind::Bool, true},
      {"approval_timeout_ms", "授权审批等待超时（毫秒）", "Approval prompt timeout (ms)",
       "应用授权与系统键鼠审批卡片等待响应的超时时间（0 表示不超时，默认 30000ms）。",
       "Timeout in milliseconds for app/system-input approval prompts (0 disables timeout, default 30000ms).",
       ConfigFieldKind::Int, 30000, 0, 2147483647},
      {"requireSystemInputApproval", "系统输入需要审批", "Require system input approval",
       "默认开启；关闭后显式系统键鼠请求不再触发二次审批，但仍受系统输入总开关约束。",
       "Require a separate session approval for explicit system input; disabling skips that prompt.",
       ConfigFieldKind::Bool, true},
      {"maxClipboardBytes", "剪贴板载荷与快照最大字节数", "Clipboard payload and snapshot byte limit",
       "粘贴载荷自身以及粘贴前保存宿主机全部可克隆剪贴板格式的字节上限（默认 33554432，即 32 MiB）；超限时 paste 返回 CLIPBOARD_LIMIT。",
       "Maximum bytes for the paste payload and for cloneable host clipboard formats snapshotted before paste (default 33554432, 32 MiB); paste returns CLIPBOARD_LIMIT when exceeded.",
       ConfigFieldKind::Int, 33'554'432, 1024, 2'147'483'647},
      {"maxAppMatches", "应用搜索最大匹配数", "Max app search matches",
       "findApps 模糊搜索的最大返回数量（默认 20）。", "Maximum findApps matches (default 20).",
       ConfigFieldKind::Int, 20, 1, 1000},
      {"recentActivityWindowMs", "窗口活动观察时长（毫秒）", "Recent activity watch window (ms)",
       "读取/操作窗口后的观察时长（默认 30000ms）。", "Window activity watch duration after a read or action (default 30000ms).",
       ConfigFieldKind::Int, 30000, 1, 2147483647},
      {"timeoutMs", "原生操作超时（毫秒）", "Native operation timeout (ms)",
       "窗口读取、UI Automation 与原生输入的超时（默认 60000ms）。", "Timeout for native window reads, UI Automation and input operations (default 60000ms).",
       ConfigFieldKind::Int, 60000, 1, 2147483647},
      {"maxClickHoldMs", "单次点击最大按住时长（毫秒）", "Max click hold (ms)",
       "click holdMs 的上限（默认 5000ms）。", "Maximum click holdMs (default 5000ms).",
       ConfigFieldKind::Int, 5000, 0, 2147483647},
      {"dragDurationMs", "拖拽默认持续时间（毫秒）", "Default drag duration (ms)",
       "未指定 durationMs 时的拖拽持续时间（默认 400ms）。", "Default drag duration when durationMs is omitted (default 400ms).",
       ConfigFieldKind::Int, 400, 1, 5000},
      {"dragSteps", "拖拽默认步数", "Default drag steps",
       "未指定 steps 时的拖拽步数（默认 20）。", "Default drag steps when omitted (default 20).",
       ConfigFieldKind::Int, 20, 1, 240},
      {"max_elements", "单次 UI 树最大元素数", "Max UI elements per snapshot",
       "单次 get_state 收集的最大无障碍节点数（默认 2000）。",
       "Maximum UI Automation elements collected per snapshot (default 2000).", ConfigFieldKind::Int, 2000, 1, 10000},
      {"max_depth", "UI 树最大遍历深度", "Max UI tree depth",
       "单次 get_state 向下遍历的最大层级（默认 25）。",
       "Maximum tree traversal depth per snapshot (default 25).", ConfigFieldKind::Int, 25, 1, 100},
  };
  m.declared_components = {
      {"tool", "cua", "Raw Windows desktop automation protocol (UIA, WGC screenshots, Level 4 background input, Level 1 system input)",
       true, true, "原始 Windows 桌面操作协议（UIA、WGC 截图、Level 4 后台输入与按需 Level 1 系统键鼠）"},
      {"tool", "cua_run_code", "Persistent TypeScript environment for multi-step desktop automation", true, true,
       "持久 TypeScript 桌面自动化程序环境（仅在非 PTC 主入口预设中直接提供）"},
      {"tool", "computer_use", "Internal legacy engine retained by cua (not directly exposed to the model)", true, true,
       "内部旧版操控引擎，供 cua 协议调度（不再直接暴露给模型）"},
      {"skill", "computer-use", "Native desktop automation workflow skill for Windows Computer Use", true, true,
       "Windows 桌面自动化操作指南技能（UIA 优先、坐标映射与输入安全约定）"},
      {"service", "cua_access", "Real-time capability, consent, yield & local runtime service", true, false,
       "实时能力探测、应用授权、礼让暂停与本地运行时服务"},
  };
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<ComputerUsePlugin>(); });
}

}  // namespace dsh::plugin
