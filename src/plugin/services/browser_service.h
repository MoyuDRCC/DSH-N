#pragma once

#include "base/result.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin {

// 内置浏览器虚拟视口仿真参数（width/height <= 0 或 preset=="responsive" 表示自适应宿主面板）
struct BrowserViewportSpec {
  std::string preset = "responsive";  // "responsive" | "desktop" | "desktop_wide" | "tablet" | "mobile" | "custom"
  int width = 0;                      // CSS 逻辑宽度（320 ~ 2560；0 表示自适应）
  int height = 0;                     // CSS 逻辑高度（320 ~ 2560；0 表示自适应）
  bool mobile = false;                // true 时启用移动端视口、触摸与移动 UA 仿真

  bool active() const noexcept { return width > 0 && height > 0 && preset != "responsive"; }
  bool operator==(const BrowserViewportSpec&) const = default;
};

// 解析预设名称为标准视口参数（未命中返回 std::nullopt）
inline std::optional<BrowserViewportSpec> resolveBrowserViewportPreset(std::string_view preset) {
  if (preset.empty() || preset == "responsive" || preset == "auto") {
    return BrowserViewportSpec{"responsive", 0, 0, false};
  }
  if (preset == "desktop") return BrowserViewportSpec{"desktop", 1280, 800, false};
  if (preset == "desktop_wide" || preset == "wide") return BrowserViewportSpec{"desktop_wide", 1440, 900, false};
  if (preset == "tablet" || preset == "ipad") return BrowserViewportSpec{"tablet", 768, 1024, true};
  if (preset == "mobile" || preset == "phone" || preset == "iphone") {
    return BrowserViewportSpec{"mobile", 390, 844, true};
  }
  return std::nullopt;
}

// 规范化视口规格：限制合理宽高并自动匹配内置预设标识
inline BrowserViewportSpec normalizeBrowserViewportSpec(BrowserViewportSpec spec) {
  if (spec.preset == "responsive" || spec.preset == "auto" || (spec.width <= 0 && spec.height <= 0)) {
    if (auto p = resolveBrowserViewportPreset(spec.preset); p.has_value()) return *p;
    return BrowserViewportSpec{"responsive", 0, 0, false};
  }
  spec.width = std::clamp(spec.width > 0 ? spec.width : 1280, 320, 2560);
  spec.height = std::clamp(spec.height > 0 ? spec.height : 800, 320, 2560);
  if (spec.width == 1280 && spec.height == 800 && !spec.mobile) spec.preset = "desktop";
  else if (spec.width == 1440 && spec.height == 900 && !spec.mobile) spec.preset = "desktop_wide";
  else if (spec.width == 768 && spec.height == 1024 && spec.mobile) spec.preset = "tablet";
  else if (spec.width == 390 && spec.height == 844 && spec.mobile) spec.preset = "mobile";
  else spec.preset = "custom";
  return spec;
}

struct DockBrowserTabInfo {
  std::string tab_id;
  std::string url;
  std::string title;
  bool active = false;
  bool loading = false;
  bool can_go_back = false;
  bool can_go_forward = false;
  BrowserViewportSpec viewport;
};

struct DockBrowserNavResult {
  std::string tab_id;
  std::string url;
  std::string title;
  bool newly_opened = false;
  BrowserViewportSpec viewport;
};

// 内置浏览器人机协同控制门控结果与动作级别（对齐 CUA 暂停/接管/急停语义）
enum class BrowserControlGateOutcome : uint8_t {
  Clear = 0,
  ResumedReobserve = 1,
  EmergencyStopped = 2,
  Cancelled = 3,
};

enum class BrowserGateAccess : uint8_t {
  ReadOnly = 0,   // 纯只读列表（如 browser_tabs list）
  Observe = 1,    // 页面观察动作（browser_snapshot / browser_screenshot），恢复后放行并清除待复查标记
  Mutating = 2,   // 页面变更/交互动作，暂停或接管恢复后要求先重新观察
};

struct BrowserControlState {
  bool paused = false;
  bool manual_takeover = false;
  bool emergency_stopped = false;
};

// 内置浏览器操控视觉提示动作类型（与右侧工作台原生 UI 叠层解耦传递）
enum class BrowserVisualAction : uint8_t {
  Navigate = 0,
  Snapshot = 1,
  Click = 2,
  Type = 3,
  PressKey = 4,
  Scroll = 5,
  Wait = 6,
  Eval = 7,
};

struct BrowserVisualCue {
  BrowserVisualAction action = BrowserVisualAction::Navigate;
  bool has_point = false;
  double x = 0.0;
  double y = 0.0;
  bool has_rect = false;
  double rect_x = 0.0;
  double rect_y = 0.0;
  double rect_w = 0.0;
  double rect_h = 0.0;
  double scroll_dx = 0.0;
  double scroll_dy = 0.0;
  int click_count = 1;
  std::string button;
  std::string label;
  bool wait_for_flight = false;
};

// 右侧工作台内置 WebView2 浏览器桥接服务（由桌面宿主 UiPluginHost 注册，按会话严格隔离）
class DockBrowserBridgeService {
public:
  virtual ~DockBrowserBridgeService() = default;

  // 列出指定会话归属的所有右侧浏览器标签页
  virtual Result<std::vector<DockBrowserTabInfo>> listTabs(std::string_view session_id,
                                                           std::stop_token stop = {}) = 0;

  // 确保指定会话拥有可用浏览器页签（缺省 tab_id 复用活跃页签或新建），仅在当前活跃会话首次打开时按配置展开右侧栏
  virtual Result<DockBrowserTabInfo> ensureTab(std::string_view session_id,
                                               std::string_view tab_id,
                                               bool create_new,
                                               bool auto_open_dock,
                                               std::stop_token stop) = 0;

  // 在指定会话的浏览器页签导航并等待页面加载完成；可选在导航前应用显式视口或新页签默认视口
  virtual Result<DockBrowserNavResult> navigate(
      std::string_view session_id,
      std::string_view tab_id,
      std::string_view url,
      bool auto_open_dock,
      int64_t timeout_ms,
      std::stop_token stop,
      const std::optional<BrowserViewportSpec>& viewport = std::nullopt,
      const std::optional<BrowserViewportSpec>& default_viewport_for_new_tab = std::nullopt) = 0;

  // 设置指定浏览器页签的虚拟视口仿真参数（桌面端通过 GPU 缩放居中呈现，移动态同步下发 CDP 触摸与 UA）
  virtual Result<DockBrowserTabInfo> setViewport(std::string_view /*session_id*/,
                                                 std::string_view /*tab_id*/,
                                                 const BrowserViewportSpec& /*spec*/,
                                                 bool /*reload_on_mode_change*/ = true,
                                                 std::stop_token /*stop*/ = {}) {
    return Error::make(ErrorDomain::Internal, "BROWSER_VIEWPORT_UNSUPPORTED",
                       "Viewport emulation is not supported by this host");
  }

  // 选中 / 后退 / 前进 / 刷新 / 关闭指定会话的浏览器页签
  virtual Result<DockBrowserTabInfo> selectTab(std::string_view session_id,
                                               std::string_view tab_id,
                                               std::stop_token stop = {}) = 0;
  virtual Result<DockBrowserNavResult> goBack(std::string_view session_id,
                                              std::string_view tab_id,
                                              int64_t timeout_ms,
                                              std::stop_token stop) = 0;
  virtual Result<DockBrowserNavResult> goForward(std::string_view session_id,
                                                 std::string_view tab_id,
                                                 int64_t timeout_ms,
                                                 std::stop_token stop) = 0;
  virtual Result<DockBrowserNavResult> reload(std::string_view session_id,
                                              std::string_view tab_id,
                                              int64_t timeout_ms,
                                              std::stop_token stop) = 0;
  virtual Result<void> closeTab(std::string_view session_id,
                                std::string_view tab_id,
                                std::stop_token stop = {}) = 0;

  // 释放已销毁会话归属的全部浏览器实例
  virtual void disposeSession(std::string_view session_id) = 0;

  // 在目标浏览器页签执行 JS 表达式并返回 JSON 字符串结果
  virtual Result<std::string> evalJs(std::string_view session_id,
                                     std::string_view tab_id,
                                     std::string_view script,
                                     int64_t timeout_ms,
                                     std::stop_token stop) = 0;

  // 直接调用目标 WebView2 实例的 Chrome DevTools Protocol (CDP) 方法
  virtual Result<std::string> callCdp(std::string_view session_id,
                                      std::string_view tab_id,
                                      std::string_view method,
                                      std::string_view params_json,
                                      int64_t timeout_ms,
                                      std::stop_token stop) = 0;

  // 向右侧内置浏览器发送视觉反馈提示（流光边框、物理虚拟指针、元素框选、扫描光带、按键胶囊等；无头端为空操作）
  virtual void reportVisualCue(std::string_view /*session_id*/,
                               std::string_view /*tab_id*/,
                               const BrowserVisualCue& /*cue*/,
                               std::stop_token /*stop*/ = {}) {}

  // 释放指定会话在内置浏览器上的视觉归属（触发 1.0s 柔和淡出）
  virtual void clearVisualSession(std::string_view /*session_id*/) {}

  // 执行浏览器工具前的人机协同门控（支持暂停阻塞、接管恢复强制复查、急停即时拦截）
  virtual BrowserControlGateOutcome waitForControlGate(std::string_view /*session_id*/,
                                                       BrowserGateAccess /*access*/,
                                                       std::stop_token /*stop*/) {
    return BrowserControlGateOutcome::Clear;
  }

  // 返回绑定到该会话急停信号的 stop_token，用于在途等待（如 browser_wait / 导航 / CDP）即时中断
  virtual std::stop_token sessionControlStopToken(std::string_view /*session_id*/) { return {}; }

  // 轮次结束或会话空闲时复位急停/暂停/待复查状态，避免遗留状态阻塞下一轮
  virtual void onTurnEndControl(std::string_view /*session_id*/) {}

  // UI 侧查询与切换每会话暂停 / 人工接管 / 急停状态
  virtual BrowserControlState queryControlState(std::string_view /*session_id*/) const { return {}; }
  virtual void setSessionPaused(std::string_view /*session_id*/, bool /*paused*/) {}
  virtual void setSessionTakeover(std::string_view /*session_id*/, bool /*takeover*/) {}
  virtual void requestSessionStop(std::string_view /*session_id*/) {}
};

}  // namespace dsh::plugin
