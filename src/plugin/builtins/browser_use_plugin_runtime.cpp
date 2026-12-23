#include "plugin/builtins/builtin_registrars.h"

#include "base/utf.h"
#include "compat/attachments.h"
#include "llm/types.h"
#include "net/url.h"
#include "plugin/services/browser_service.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "plugin/builtins/browser_use_plugin_internal.h"

namespace dsh::plugin {

using namespace browser_use_plugin_detail;

namespace {

class BrowserUseBuiltinPlugin final : public IPlugin {
public:
  Result<void> activate(PluginContext& ctx) override {
    state_ = std::make_shared<BrowserPluginState>();
    state_->services = ctx.serviceRegistryPtr();
    state_->setConfig(parseBrowserUseConfig(ctx.config()));

    auto st = state_;
    ctx.on<agent::SessionDisposedNotice>([st](const agent::SessionDisposedNotice& ev) {
      st->clearClickMarker(ev.session_id);
      if (auto b = st->bridge()) {
        if (!ev.session_id.empty()) b->clearVisualSession(ev.session_id);
        b->disposeSession(ev.session_id);
      }
    });
    ctx.on<agent::SessionEventNotice>([st](const agent::SessionEventNotice& ev) {
      if ((ev.event.type == "turn/end" || ev.event.type == "agent/idle") && !ev.session.session_id.empty()) {
        st->clearClickMarker(ev.session.session_id);
        if (auto b = st->bridge()) {
          b->clearVisualSession(ev.session.session_id);
          b->onTurnEndControl(ev.session.session_id);
        }
      }
    });
    // 只读 browser_tabs(list) 无需弹出审批对话框
    ctx.intercept<agent::ToolPreExecuteContext>(
        [](agent::ToolPreExecuteContext& pre, const std::function<void()>& next) {
          if (pre.tool_name == "browser_tabs" && pre.parsed_args.is_object()) {
            const std::string act = toLowerAscii(llm::jsonStrOr(pre.parsed_args, "action", "list"));
            if (act.empty() || act == "list") {
              pre.propose(agent::ApprovalDecision::Allow, "Read-only browser tab listing");
            }
          }
          next();
        });

    auto reg = [&](std::string name, std::string desc, nlohmann::json schema, bool mutating, std::string guidance,
                   agent::ToolResult (*fn)(BrowserPluginState&, const nlohmann::json&, const agent::ToolExecutionContext&)) {
      ctx.registerTool(std::make_shared<BuiltinBrowserTool>(
          st, std::move(name), std::move(desc), std::move(schema), mutating, std::move(guidance),
          [st, fn](const nlohmann::json& a, const agent::ToolExecutionContext& c) { return fn(*st, a, c); }));
    };

    auto sObj = [](nlohmann::json props, nlohmann::json req = {}) {
      nlohmann::json o = {{"type", "object"}, {"properties", std::move(props)}};
      if (!req.empty()) o["required"] = std::move(req);
      return o;
    };
    const nlohmann::json strT = {{"type", "string"}}, intT = {{"type", "integer"}}, boolT = {{"type", "boolean"}};
    const nlohmann::json presetEnum = {
        {"type", "string"}, {"enum", {"responsive", "desktop", "desktop_wide", "tablet", "mobile"}}};
    const nlohmann::json vpWidthT = {{"type", "integer"}, {"description", "Custom CSS viewport width in pixels (320-2560)."}};
    const nlohmann::json vpHeightT = {{"type", "integer"}, {"description", "Custom CSS viewport height in pixels (320-2560)."}};
    const nlohmann::json vpMobileT = {{"type", "boolean"}, {"description", "Enable mobile touch and mobile User-Agent emulation."}};
    const nlohmann::json vpReloadT = {{"type", "boolean"}, {"description", "Reload page when switching desktop/mobile UA mode (default true)."}};
    // 标准对象 Schema（避免 oneOf 导致 Gemini 等严格 Schema 网关报 400）；实现层仍宽容兼容快捷字符串入参
    const nlohmann::json vpParamSchema = {
        {"type", "object"},
        {"description", "Optional emulated viewport: pass {preset} ('responsive'|'desktop'|'desktop_wide'|'tablet'|'mobile') or custom {width, height, mobile}."},
        {"properties", {{"preset", presetEnum}, {"width", vpWidthT}, {"height", vpHeightT}, {"mobile", vpMobileT}}},
    };
    reg("browser_navigate", "Navigate this session's built-in dock browser tab to an HTTP(S) URL (optionally setting emulated viewport).",
        sObj({{"url", strT}, {"tab_id", strT}, {"viewport", vpParamSchema}}, {"url"}),
        true, std::string(kBrowserPromptGuidance), &execNavigate);
    reg("browser_set_viewport", "Set the emulated device viewport preset or custom CSS width/height of a built-in browser tab.",
        sObj({{"preset", presetEnum}, {"width", vpWidthT}, {"height", vpHeightT}, {"mobile", vpMobileT},
              {"reload", vpReloadT}, {"tab_id", strT}}),
        true, {}, &execSetViewport);
    reg("browser_snapshot", "Capture a semantic page snapshot with interactive element refs (e1, e2, ...).",
        sObj({{"tab_id", strT}, {"max_chars", intT}}), false, {}, &execSnapshot);
    reg("browser_click", "Click a page element via trusted CDP mouse input using snapshot ref or CSS selector.",
        sObj({{"ref", strT}, {"selector", strT}, {"button", {{"type", "string"}, {"enum", {"left", "right", "middle"}}}},
              {"double_click", boolT}, {"tab_id", strT}}), true, {}, &execClick);
    reg("browser_type", "Focus an input element and type Unicode text via CDP.",
        sObj({{"ref", strT}, {"selector", strT}, {"text", strT}, {"clear", boolT}, {"submit", boolT}, {"tab_id", strT}}, {"text"}),
        true, {}, &execType);
    reg("browser_press_key", "Send a keyboard key or shortcut chord (e.g. 'Enter', 'Ctrl+A') via CDP.",
        sObj({{"key", strT}, {"tab_id", strT}}, {"key"}), true, {}, &execPressKey);
    reg("browser_scroll", "Scroll the viewport or target element via CDP mouse wheel.",
        sObj({{"direction", {{"type", "string"}, {"enum", {"down", "up", "left", "right"}}}},
              {"amount", intT}, {"ref", strT}, {"selector", strT}, {"tab_id", strT}}), true, {}, &execScroll);
    reg("browser_screenshot", "Capture a PNG screenshot of the built-in browser page (works even when dock is closed).",
        sObj({{"full_page", boolT}, {"tab_id", strT}}), false, {}, &execScreenshot);
    reg("browser_wait", "Wait for a CSS selector, visible text, or fixed duration.",
        sObj({{"selector", strT}, {"text", strT}, {"ms", intT}, {"timeout_ms", intT}, {"tab_id", strT}}), false, {}, &execWait);
    reg("browser_eval", "Evaluate a JavaScript expression in the active page via CDP Runtime.evaluate.",
        sObj({{"expression", strT}, {"tab_id", strT}}, {"expression"}), true, {}, &execEval);
    reg("browser_tabs", "Manage built-in browser tabs owned by this session: list, new, select, back, forward, reload, close.",
        sObj({{"action", {{"type", "string"}, {"enum", {"list", "new", "select", "back", "forward", "reload", "close"}}}},
              {"tab_id", strT}, {"url", strT}, {"viewport", vpParamSchema}}, {"action"}), true, {}, &execTabs);
    return Result<void>::success();
  }

  bool onConfigChanged(const nlohmann::json& new_cfg) override {
    if (!state_) return false;
    const auto prev = state_->config();
    const auto next = parseBrowserUseConfig(new_cfg);
    state_->setConfig(next);
    if (prev.visual_effects && !next.visual_effects) {
      if (auto b = state_->bridge()) b->clearVisualSession({});
    }
    return true;
  }

private:
  std::shared_ptr<BrowserPluginState> state_;
};

constexpr const char* kBrowserDetailZh = R"MD(## 功能说明

免 Node.js、零外部进程，直接通过原生 **Edge WebView2 + CDP** 操控右侧工作台内置浏览器：

- **自动展开且后台无感保活**：当前活跃会话首次导航时自动展开右侧栏实时呈现；即使手动收起右侧栏或切换至其他会话，原会话的浏览器实例仍在独立离屏视口中稳定运行，互不干扰。
- **语义快照与真实键鼠交互**：提供 `browser_navigate`、`browser_set_viewport`、`browser_snapshot`、`browser_click`、`browser_type`、`browser_press_key`、`browser_scroll`、`browser_screenshot`、`browser_wait`、`browser_eval` 与 `browser_tabs` 全套能力，支持真实 `isTrusted` 键鼠输入、设备视口仿真与多模态截屏。
- **人机协同接管**：遇到登录或验证码时可直接在右侧浏览器手动操作，共享当前浏览器会话状态。
)MD";

constexpr const char* kBrowserDetailEn = R"MD(## Overview

Zero-Node, built-in browser automation powered directly by native **Edge WebView2 + CDP** in the right dock:

- **Auto-open & background keep-alive**: Automatically expands the right dock on the first navigation in the active session; collapsing the right dock or switching to another chat session keeps each session's browser instance alive in its own offscreen viewport without interference.
- **Semantic snapshots & trusted input**: Exposes `browser_navigate`, `browser_set_viewport`, `browser_snapshot`, `browser_click`, `browser_type`, `browser_press_key`, `browser_scroll`, `browser_screenshot`, `browser_wait`, `browser_eval`, and `browser_tabs` with real `isTrusted` input events, device viewport emulation, and multimodal PNG screenshots.
)MD";

}  // namespace

void registerBrowserUsePlugin(PluginManager& mgr) {
  PluginManifest m;
  m.id = "browser-use";
  m.package_name.clear();
  m.name_zh = "浏览器操控";
  m.name_en = "Browser automation";
  m.desc_zh = "免 Node 零依赖操控右侧内置浏览器，支持语义快照、真实点击输入与截屏；收起侧栏或切换会话均不受影响";
  m.desc_en = "Zero-Node automation of the built-in right-dock WebView2 browser with session isolation and background keep-alive";
  m.detail_zh = kBrowserDetailZh;
  m.detail_en = kBrowserDetailEn;
  m.icon = "globe";
  m.experimental = false;
  m.listed_by_default = true;
  m.hidden_until_enabled = false;
  m.default_enabled = false;

  m.config_schema = {
      {"auto_open_dock", "首次打开时自动展开右侧栏", "Auto-open right dock",
       "当前会话首次打开浏览器页签时自动展开右侧工作台；手动收起侧栏后不会反复弹出。",
       "Automatically open the right dock when creating the first browser tab in the active session.",
       ConfigFieldKind::Bool, true, 0, 0, {}},
      {"visual_effects", "操控视觉特效与虚拟指针", "Automation visual effects & pointer",
       "在内置浏览器中展示与电脑操作一致的钴蓝流光边框、物理虚拟指针、点击涟漪、元素高亮与快捷键提示（遵循系统减动设置，绝不污染截图）。",
       "Show cobalt glow border, physical virtual pointer, click ripples, element spotlight, and key HUD in the built-in browser (respects reduced motion and never pollutes screenshots).",
       ConfigFieldKind::Bool, true, 0, 0, {}},
      {"default_viewport", "新建页签默认视口尺寸", "Default viewport for new tabs",
       "Agent 新建内置浏览器页签时采用的默认视口预设；已有页签或用户手动切换的尺寸不会被覆盖。",
       "Default viewport preset when the agent opens a new browser tab; existing or manually changed tabs are preserved.",
       ConfigFieldKind::Select, "responsive", 0, 0,
       {{"responsive", "自适应（跟随右侧栏）"},
        {"desktop", "桌面标准（1280×800）"},
        {"desktop_wide", "桌面宽屏（1440×900）"},
        {"tablet", "平板（768×1024）"},
        {"mobile", "手机（390×844）"}},
       {{"responsive", "Responsive (fit dock)"},
        {"desktop", "Desktop (1280×800)"},
        {"desktop_wide", "Wide desktop (1440×900)"},
        {"tablet", "Tablet (768×1024)"},
        {"mobile", "Mobile (390×844)"}}},
      {"allowed_domains", "允许访问的域名白名单", "Allowed domains",
       "可选，用逗号分隔允许访问的域名（如 github.com, example.com）；留空表示不限制。",
       "Optional comma-separated domain allowlist; leave empty to allow all http(s) hosts.",
       ConfigFieldKind::String, "", 0, 0, {}},
      {"timeout_ms", "操作超时时间（毫秒）", "Operation timeout (ms)",
       "页面导航、脚本执行与 CDP 交互的单次等待上限（5000–120000 毫秒）。",
       "Maximum wait duration for navigation, scripts, and CDP calls (5000–120000 ms).",
       ConfigFieldKind::Int, 30'000, 5'000, 120'000, {}},
  };

  m.declared_components = {
      {"tool", "browser_navigate", "Navigate this session's built-in browser tab to an HTTP(S) URL", true, true, "在当前会话右侧内置浏览器中打开指定 HTTP(S) 网址"},
      {"tool", "browser_set_viewport", "Set emulated viewport preset or custom dimensions on a browser tab", true, true, "切换右侧内置浏览器的设备尺寸预设或自定义宽高（支持移动端仿真）"},
      {"tool", "browser_snapshot", "Capture semantic page snapshot with interactive element refs", true, true, "抓取当前页面的语义结构快照与可交互元素编号"},
      {"tool", "browser_click", "Click a page element via trusted CDP mouse input", true, true, "按编号或 CSS 选择器以真实鼠标事件点击页面元素"},
      {"tool", "browser_type", "Type Unicode text into a focused input via CDP", true, true, "向页面输入框填写文本（支持清空与回车提交）"},
      {"tool", "browser_press_key", "Send keyboard keys or shortcuts via CDP", true, true, "向页面发送按键或快捷键组合"},
      {"tool", "browser_scroll", "Scroll viewport or element via CDP mouse wheel", true, true, "滚动当前页面视口或目标容器"},
      {"tool", "browser_screenshot", "Capture PNG screenshot (works even when dock is closed)", true, true, "抓取当前网页 PNG 截图并传给视觉模型（收起侧栏也可用）"},
      {"tool", "browser_wait", "Wait for CSS selector, text, or fixed duration", true, true, "等待指定元素或文本出现"},
      {"tool", "browser_eval", "Evaluate JavaScript in the page via CDP", true, true, "在当前页面上下文中执行 JavaScript 表达式"},
      {"tool", "browser_tabs", "Manage built-in browser tabs in this session", true, true, "管理当前会话的右侧浏览器页签（列表/新建/切换/后退/前进/刷新/关闭）"},
  };

  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<BrowserUseBuiltinPlugin>(); });
}

}  // namespace dsh::plugin
