#include "plugin/desktop/desktop_builtins.h"

#include "plugin/plugin_context.h"
#include "plugin/plugin_manager.h"

#include <memory>
#include <utility>

#ifdef _WIN32
#  include "agent/tool.h"
#  include "compat/attachments.h"
#  include "compat/paths.h"
#  include "llm/types.h"
#  include "plugin/desktop/cua/cua_runtime_hub.h"
#  include "plugin/desktop/cua/cua_skill.h"

#  include <algorithm>
#  include <filesystem>
#  include <fstream>
#  include <optional>
#  include <string>
#  include <string_view>
#endif

namespace dsh::plugin {

namespace {

#ifdef _WIN32
using namespace cua;

bool isSystemInputAction(std::string_view act) noexcept {
  return act == "mouse_move" || act == "click" || act == "toggle_mouse" || act == "drag" ||
         act == "scroll" || act == "type_text" || act == "paste" || act == "press_key" ||
         act == "send_key_event" || act == "release_held_inputs";
}

CuaConfig parseCuaConfig(const nlohmann::json& cfg) {
  CuaConfig out;
  if (!cfg.is_object()) return out;
  out.allow_all_apps = cfg.value("allow_all_apps", false);
  out.block_system_input = cfg.value("block_system_input", true);
  out.max_elements = std::clamp(cfg.value("max_elements", 2000), 50, 2000);
  out.max_depth = std::clamp(cfg.value("max_depth", 25), 2, 30);
  out.yield_on_user_input = cfg.value("yield_on_user_input", true);
  out.preserve_clipboard = cfg.value("preserve_clipboard", true);
  out.show_floating_pip = cfg.value("show_floating_pip", true);
  out.block_preview = cfg.value("block_preview", false);
  out.block_animations = cfg.value("block_animations", false);
  out.sandbox_enabled = cfg.value("sandbox_enabled", false);
  out.sandbox_backend = cfg.value("sandbox_backend", std::string{"windows_sandbox"});
  if (out.sandbox_backend != "windows_sandbox" && out.sandbox_backend != "remote_agent") {
    out.sandbox_backend = "windows_sandbox";
  }
  out.sandbox_workspace_mount = cfg.value("sandbox_workspace_mount", std::string{"readonly"});
  if (out.sandbox_workspace_mount != "none" && out.sandbox_workspace_mount != "readonly" &&
      out.sandbox_workspace_mount != "readwrite") {
    out.sandbox_workspace_mount = "readonly";
  }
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
    const bool allow_sys = !hub_->config().block_system_input;
    nlohmann::json actions = nlohmann::json::array({
        "get_capabilities", "list_apps", "get_app", "launch_app",
        "list_windows", "activate", "show",
        "get_state", "list_actions", "perform_action", "invoke", "set_value", "select_text",
        "screenshot",
    });
    if (allow_sys) {
      for (const char* a : {"mouse_move", "click", "toggle_mouse", "drag", "scroll",
                            "type_text", "paste", "press_key", "send_key_event", "release_held_inputs"}) {
        actions.push_back(a);
      }
    }
    nlohmann::json params = nlohmann::json::parse(R"JSON({
          "type": "object",
          "properties": {
            "action": { "type": "string" },
            "selector": { "type": "string", "description": "App display name, AUMID, or absolute .exe path for get_app" },
            "app_handle": { "type": "string", "description": "Authorized application handle returned by get_app" },
            "window_id": { "type": "string", "description": "Hex HWND string (e.g. 0x1A02B4) from list_windows" },
            "snapshot_id": { "type": "string", "description": "Snapshot ID returned by get_state" },
            "element_id": { "type": "string", "description": "Element reference (e.g. e12) from get_state" },
            "uia_action": { "type": "string", "description": "Action name from list_actions for perform_action" },
            "argument": { "description": "Optional argument for perform_action (string or number)" },
            "details": { "type": "boolean", "description": "Include automation_id and window-relative rects in get_state" },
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
            "format": { "type": "string", "enum": ["text", "html"] },
            "selection_type": { "type": "string", "enum": ["text", "cursor_before", "cursor_after"] },
            "key": { "type": "string", "description": "Key name or combo (e.g. Enter, Tab, Ctrl+S, F5)" }
          },
          "required": ["action"]
        })JSON");
    params["properties"]["action"]["enum"] = std::move(actions);
    return {
        "computer_use",
        allow_sys
            ? "Control authorized Windows desktop applications (locally or inside an isolated sandbox) via UI Automation, "
              "per-window capture, and coordinate-mapped mouse/keyboard input."
            : "Inspect and control authorized Windows desktop applications via UI Automation and per-window capture "
              "(system mouse/keyboard input is disabled).",
        std::move(params),
    };
  }

  bool isMutating() const noexcept override { return true; }
  bool isConcurrencySafe(const nlohmann::json& args) const noexcept override {
    const std::string a = trimAscii(llm::jsonStrOr(args, "action"));
    return a == "get_capabilities" || a == "list_apps" || a == "list_windows" || a == "get_state" ||
           a == "list_actions" || a == "screenshot";
  }
  std::string promptGuidance() const override {
    return builtinCuaToolGuidance(!hub_->config().block_system_input);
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
    if (ctx.stop.stop_requested()) return {"CANCELLED: Tool call cancelled", true};

    // 新动作开始时清除上一次残留的急停标（若是同轮内由 stop_token 取消会直接在上面拦住）
    if (hub_->yieldGuard().isEmergencyStopped()) {
      hub_->yieldGuard().clearStopFlag();
    }

    const auto cfg = hub_->config();
    if (cfg.block_system_input && isSystemInputAction(act)) {
      return {"SYSTEM_INPUT_BLOCKED: System mouse/keyboard input action '" + act +
                  "' is disabled. System input is disabled by the user in Computer Use settings, so you cannot request it.",
              true};
    }
    if (cfg.sandbox_enabled) {
      std::string sbx_err;
      if (!hub_->ensureSandboxReady(ctx.workspace_root, sbx_err, ctx.stop)) {
        return {"SANDBOX_UNAVAILABLE: " + (sbx_err.empty() ? "Sandbox backend is not ready" : sbx_err), true};
      }
      if (!hub_->waitWhileManualTakeover(ctx.stop)) {
        return {"USER_INTERRUPTED: Automation interrupted during manual takeover", true};
      }
    }

    // 解析应用授权：get_app 走两段式（先由当前后端只读解析应用身份，再由宿主机统一授权）
    std::optional<CuaAppInfo> auth_app;
    if (act == "get_app") {
      hub_->beginActionTrace(act, llm::jsonStrOr(args, "selector"), "");
      struct TraceEnd { CuaRuntimeHub* h; ~TraceEnd() { h->endActionTrace(); } } te{hub_.get()};

      CuaBackendRequest r_req{ctx.session_id, "_resolve_app", args, std::nullopt, cfg, ctx.model_supports_images, ctx.dsh_home};
      const auto resolved = hub_->activeBackend().execute(r_req, ctx.stop);
      if (!resolved.ok) return {resolved.output, true};

      const auto& j = resolved.program_value.value();
      CuaAppInfo app;
      app.app_id = j.value("app_id", std::string{});
      app.display_name = j.value("display_name", std::string{});
      app.exe_path = j.value("exe_path", std::string{});
      app.aumid = j.value("aumid", std::string{});
      app.running = j.value("running", false);
      app.window_count = j.value("window_count", 0);

      auto handle = hub_->consent().ensureAppAuthorized(
          ctx.session_id, ctx.call_id, ctx.delegation_depth, app, ctx.interaction, ctx.stop);
      if (!handle) return {handle.error().code + ": " + handle.error().message, true};
      hub_->recordSessionAppAccess(ctx.session_id, app);

      // 若目标应用未运行，在获得用户授权后于后台自动启动
      if (!app.running && (!app.exe_path.empty() || !app.aumid.empty())) {
        CuaBackendRequest launch_req{ctx.session_id, "launch_app", nlohmann::json::object(),
                                     app, cfg, ctx.model_supports_images, ctx.dsh_home};
        const auto launched = hub_->activeBackend().execute(launch_req, ctx.stop);
        if (!launched.ok) return {launched.output, true};
        app.running = true;
      }

      CuaBackendRequest lw_req{ctx.session_id, "list_windows", nlohmann::json::object(), app, cfg, ctx.model_supports_images, ctx.dsh_home};
      const auto lw = hub_->activeBackend().execute(lw_req, ctx.stop);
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

    const bool needs_app = (act != "get_capabilities" && act != "list_apps" && act != "list_actions" &&
                            act != "perform_action" && act != "invoke" && act != "set_value" &&
                            act != "select_text" && act != "release_held_inputs");
    if (needs_app) {
      auto resolved = hub_->consent().resolveAuthorizedApp(ctx.session_id, llm::jsonStrOr(args, "app_handle"));
      if (!resolved) return {resolved.error().code + ": " + resolved.error().message, true};
      auth_app = std::move(*resolved);
      hub_->recordSessionAppAccess(ctx.session_id, *auth_app);
    }

    // 仅本机桌面操控（非隔离沙盒）允许系统键鼠时，执行每会话二次审批门控
    if (!cfg.sandbox_enabled && !cfg.block_system_input && isSystemInputAction(act)) {
      auto sys_auth = hub_->consent().ensureSystemInputAuthorized(
          ctx.session_id, ctx.call_id, ctx.delegation_depth, ctx.interaction, ctx.stop);
      if (!sys_auth) {
        return {sys_auth.error().code + ": " + sys_auth.error().message, true};
      }
    }

    hub_->beginActionTrace(act, auth_app ? auth_app->display_name : std::string{}, "");
    struct TraceEnd { CuaRuntimeHub* h; ~TraceEnd() { h->endActionTrace(); } } te{hub_.get()};

    CuaBackendRequest req;
    req.session_id = ctx.session_id;
    req.action = act;
    req.args = args;
    req.authorized_app = auth_app;
    req.config = cfg;
    req.model_supports_images = ctx.model_supports_images;
    req.dsh_home = ctx.dsh_home;

    auto resp = hub_->activeBackend().execute(req, ctx.stop);

    // 记录点击/拖拽归一化落点，供悬浮画中画实时渲染视觉反馈
    if (resp.ok && resp.meta && resp.meta->is_object() && resp.meta->contains("marker_action")) {
      const double nx = cfg.sandbox_enabled ? resp.meta->value("screen_nx", -1.0) : resp.meta->value("win_nx", -1.0);
      const double ny = cfg.sandbox_enabled ? resp.meta->value("screen_ny", -1.0) : resp.meta->value("win_ny", -1.0);
      hub_->recordActionMarker(nx, ny, resp.meta->value("marker_action", std::string{}));
    }

    // get_capabilities 补充宿主机授权模式与执行模式标识
    if (resp.ok && act == "get_capabilities" && resp.program_value && resp.program_value->is_object()) {
      auto j = *resp.program_value;
      j["allow_all_apps"] = hub_->isSessionAllowAll(ctx.session_id);
      j["execution_mode"] = cfg.sandbox_enabled ? cfg.sandbox_backend : "local";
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
#endif

class ComputerUsePlugin final : public IPlugin {
public:
  Result<void> activate(PluginContext& ctx) override {
#ifndef _WIN32
    // 桌面操控仅支持 Windows；非 Windows 平台共用开启 ui-cua 的 $DSH_HOME 时跳过注册工具、技能与服务
    (void)ctx;
    return Result<void>::success();
#else
    hub_ = std::make_shared<CuaRuntimeHub>(ctx.dshHome());
    hub_->applyConfig(parseCuaConfig(ctx.config()));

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

    // 注册随附的 computer-use 技能文档
    {
      std::error_code ec;
      const auto skill_dir = compat::nativeDataDir(ctx.dshHome()) / "skills" / "computer-use";
      std::filesystem::create_directories(skill_dir, ec);
      const auto skill_md = skill_dir / "SKILL.md";
      const std::string_view body = builtinComputerUseSkillMarkdown();
      bool need_write = !std::filesystem::is_regular_file(skill_md, ec);
      if (!need_write && std::filesystem::file_size(skill_md, ec) != body.size()) need_write = true;
      if (need_write) {
        std::ofstream fout(compat::toNativeLongPath(skill_md), std::ios::binary | std::ios::trunc);
        if (fout.is_open()) fout.write(body.data(), static_cast<std::streamsize>(body.size()));
      }
      compat::SkillDescriptor sk;
      sk.name = "computer-use";
      sk.description = std::string(builtinComputerUseSkillDescription());
      sk.skill_md_path = skill_md;
      ctx.registerBundledSkill(std::move(sk));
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
    hub_->applyConfig(parseCuaConfig(new_cfg));
    return true;
#endif
  }

#ifdef _WIN32
private:
  std::shared_ptr<CuaRuntimeHub> hub_;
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
  m.default_enabled = false;
#ifndef _WIN32
  m.hidden_from_manager = true;
#endif
  m.config_schema = {
      {"block_system_input", "禁止请求使用系统鼠标和键盘", "Block system mouse and keyboard input requests",
       "默认开启（禁止请求系统键鼠，仅允许 UI Automation 与截屏）；关闭后允许在会话中申请系统鼠标和键盘控制（对应 ui-cua.blockSystemInput）。",
       "Blocked by default (UI Automation & screenshots only). Turn off to allow requesting system mouse and keyboard input (ui-cua.blockSystemInput).",
       ConfigFieldKind::Bool, true},
      {"block_preview", "关闭实时预览", "Disable live previews",
       "开启后关闭智能体操作应用时的窗口实时预览浮窗（对应 ui-cua.blockPreview）。",
       "Hide live previews of automated app windows inside DeepSeek Harness (ui-cua.blockPreview).",
       ConfigFieldKind::Bool, false},
      {"block_animations", "关闭操作动画", "Disable operation animations",
       "开启后关闭虚拟指针和边框的动态过渡动画，切换为静态呈现以降低延迟与资源占用（对应 ui-cua.blockAnimations）。",
       "Disable virtual cursor and border transition animations for lower latency and resource usage (ui-cua.blockAnimations).",
       ConfigFieldKind::Bool, false},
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
      {"tool", "computer_use", "24-action Windows desktop & sandbox automation tool (UIA + WGC + Input)", true, true,
       "24 动作 Windows 桌面与隔离沙盒操控工具（UIA 语义树、WGC 截屏、多屏键鼠与悬浮画中画）"},
      {"skill", "computer-use", "Native desktop automation workflow skill for Windows Computer Use", true, true,
       "Windows 桌面自动化操作指南技能（UIA 优先、坐标映射与输入安全约定）"},
      {"service", "cua_access", "Real-time capability, consent, yield & sandbox runtime service", true, false,
       "实时能力探测、应用授权、礼让暂停与隔离沙盒控制服务"},
  };
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<ComputerUsePlugin>(); });
}

}  // namespace dsh::plugin
