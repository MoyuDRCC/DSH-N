#pragma once

#include "plugin/desktop/visual/agent_feedback_motion.h"
#include "plugin/services/browser_service.h"
#include "ui/theme/dsh_theme.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::ui {

struct BrowserRippleFx {
  float x = 0.f;
  float y = 0.f;
  int64_t start_ms = 0;
  float size_scale = 1.f;
  bool static_still = false;
  bool secondary_tint = false;  // 右键/中键区分色调
};

struct BrowserSpotlightFx {
  float x = 0.f;
  float y = 0.f;
  float w = 0.f;
  float h = 0.f;
  int64_t start_ms = 0;
  int64_t duration_ms = 780;
  bool is_input = false;
};

struct BrowserScrollFx {
  float x = 0.f;
  float y = 0.f;
  float dx = 0.f;
  float dy = 0.f;
  int64_t start_ms = 0;
};

struct BrowserKeyHudFx {
  std::wstring text;
  int64_t start_ms = 0;
};

// 单个内置浏览器页签的 Agent 操控视觉反馈状态（按会话与页签独立持有，仅在 UI 线程读写）
struct BrowserVisualState {
  plugin::visual::FeedbackPresence border_presence;
  plugin::visual::FeedbackPresence pointer_presence;

  int64_t border_appear_ms = 0;
  float border_frozen_sec = 0.f;
  bool border_was_fading = false;

  // 物理虚拟指针轨迹与姿态
  bool has_pointer_pos = false;
  float cur_x = 0.f;
  float cur_y = 0.f;
  double cur_angle = 0.0;
  double cur_spin = 0.0;
  double cur_axial = 1.0;
  int64_t flight_start_ms = 0;
  double flight_dur_sec = 0.0;
  std::vector<plugin::visual::PointerSample> trajectory;
  int64_t aura_epoch_ms = 0;

  // 按压微动效与原地涟漪队列
  int64_t press_start_ms = 0;
  int press_clicks = 1;
  bool press_still = false;
  bool press_secondary = false;
  std::vector<BrowserRippleFx> ripples;

  // 浏览器专属反馈：元素框选、快照雷达扫描、滚动方向波纹、快捷键胶囊与状态摘要
  BrowserSpotlightFx spotlight;
  int64_t scan_start_ms = 0;
  BrowserScrollFx scroll_fx;
  BrowserKeyHudFx key_hud;

  plugin::BrowserVisualAction last_action = plugin::BrowserVisualAction::Navigate;
  std::wstring status_label;
  int64_t status_until_ms = 0;
  bool toolbar_badge_mounted = false;  // 标记顶栏徽章是否处于挂载态，淡出归零时精准触发一次 compose 收起
};

// 应用来自 browser-use 插件的视觉提示；返回若需同步等待指针飞抵时的建议等待毫秒数（不可见或减动时返回 0）
int64_t applyBrowserVisualCue(BrowserVisualState& st,
                              std::string_view session_id,
                              const plugin::BrowserVisualCue& cue,
                              double zoom_factor,
                              bool viewport_visible,
                              bool reduced_motion);

// 释放指定会话在当前页签的视觉归属（触发 1.0s 柔和淡出）
void clearBrowserVisualSession(BrowserVisualState& st, std::string_view session_id);

// 判断当前页签是否存在尚未结束的视觉状态（用于判断是否挂载叠层与工具栏徽章）
bool hasActiveBrowserVisual(const BrowserVisualState& st) noexcept;

// 格式化当前浏览器最近一次 Agent 动作摘要（供顶栏控制条与折叠迷你状态胶囊复用）
std::wstring formatBrowserActionSummary(const BrowserVisualState& st, bool english);

// 在 DirectComposition 合成模式下叠绘于 NativeWebView 上方的点击穿透特效层（零截屏污染、零 DOM 侵入）
// virtual_vp 非空时自动将坐标、流光边框与元素高亮精准对齐至 GPU 居中舞台矩形；暂停/人工接管时切换暖琥珀边框提示
// 注意：可在外层 Key 内无条件调用，通过 visible 参数开关绘制以保证内部 usePaintTick Hook 顺序绝对稳定
void renderBrowserVisualOverlay(const std::shared_ptr<BrowserVisualState>& st,
                                bool english,
                                el::WebViewVirtualViewport virtual_vp = {},
                                float corner_radius = 0.f,
                                plugin::BrowserControlState ctrl_state = {},
                                bool visible = true);

}  // namespace dsh::ui
