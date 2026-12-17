#include "ui/widgets/view_common.h"

#include "el/widgets/interaction.h"

#include "base/utf.h"
#include "el/core/animation.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/shortcut_catalog.h"
#include "ui/views/shell/update_views.h"
#include "ui/widgets/markdown_image_cache.h"

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <memory>
#include <utility>

#ifdef _WIN32
#  include <windows.h>
#endif

namespace dsh::ui {

namespace {

// 零重组平滑悬停背景视觉数据（同时插值 hoverT 与 activeT 按压态）
struct HoverSurfaceVisual : el::VisualBase {
  el::Color rest_bg;
  el::Color hover_bg;
  el::Color active_bg{0u};
  el::Color border_col;
  float border_w = 0.f;
  float radius = 8.f;
};

// 语义安全的悬停/按压底色插值：
// 不透明静息底 + 半透明高亮层 → 先 source-over 合成目标实色再线性过渡，避免卡片在深/浅不同背板上失真；
// 其余情况（含透明静息底）直接走 el::Color::mix 的预乘 Alpha 插值
el::Color blendSurfaceTint(el::Color rest, el::Color target, float t) noexcept {
  if (t <= 0.001f || target.a() == 0u) return rest;
  if (rest.a() >= 255u && target.a() < 255u) return rest.mix(target.compositeOver(rest), t);
  return rest.mix(target, t);
}

void drawHoverSurface(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const HoverSurfaceVisual*>(vp);
  const float ht = std::clamp(v.hoverT, 0.f, 1.f);
  const float at = std::clamp(v.activeT, 0.f, 1.f);
  el::Color fill = blendSurfaceTint(v.rest_bg, v.hover_bg, ht);
  if (at > 0.005f) {
    if (v.active_bg.a() > 0) {
      fill = blendSurfaceTint(fill, v.active_bg, at);
    } else if (v.hover_bg.a() > 0) {
      // 未指定专用按压色时自动加深悬停态透明度，避免按压无反馈且不产生深灰跳变
      const float boosted = std::min(1.f, (static_cast<float>(v.hover_bg.a()) / 255.f) * 1.45f);
      fill = blendSurfaceTint(fill, v.hover_bg.withAlpha(boosted), at);
    }
  }
  if (fill.a() > 0) {
    if (v.radius > 0.f) {
      cv.fillRoundRect(v.bounds, v.radius, fill);
    } else {
      cv.fillRect(v.bounds, fill);
    }
  }
  if (v.border_w > 0.f && v.border_col.a() > 0) {
    if (v.radius > 0.f) {
      cv.strokeRoundRect(v.bounds, v.radius, v.border_col, v.border_w);
    } else {
      cv.strokeRoundRect(v.bounds, 0.f, v.border_col, v.border_w);
    }
  }
}

// 左上角 16px 圆角画布视觉数据（drawOver 扣角以保证滚动内容亦被完美圆角裁剪）
struct RoundedCanvasVisual : el::VisualBase {
  el::Color canvas_bg;
  el::Color chrome_bg;
  float radius = 16.f;
  bool round_top_left = true;
};

void drawRoundedCanvasBg(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const RoundedCanvasVisual*>(vp);
  cv.fillRect(v.bounds, v.canvas_bg);
}

void drawRoundedCanvasOverlay(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const RoundedCanvasVisual*>(vp);
  const float x = v.bounds.x;
  const float y = v.bounds.y;
  const float w = v.bounds.w;
  const float h = v.bounds.h;

  if (v.round_top_left && v.radius > 0.5f) {
    const float r = std::min({v.radius, w * 0.5f, h * 0.5f});
    constexpr float kKappa = 0.55228475f;
    const float c = r * (1.f - kKappa);

    // 用标题栏/侧栏同色覆盖左上圆弧外侧三角区，形成无锯齿嵌入式圆角（对齐原版 Windows 画布无硬描边）
    el::Path mask;
    mask.moveTo(x - 0.5f, y - 0.5f)
        .lineTo(x + r, y - 0.5f)
        .lineTo(x + r, y)
        .cubicTo(x + c, y, x, y + c, x, y + r)
        .lineTo(x - 0.5f, y + r)
        .close();
    cv.fillPath(mask, v.chrome_bg);
  }
}

// 纵向渐变遮罩绘制
struct VerticalFadeVisual : el::VisualBase {
  el::Color top_col;
  el::Color bot_col;
};

void drawVerticalFade(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const VerticalFadeVisual*>(vp);
  cv.fillRectGradient(v.bounds, el::LinearGradient::vertical(v.bounds, v.top_col, v.bot_col));
}

struct BottomFadeOverlayVisual : el::VisualBase {
  el::Color bg;
  float fade_h = 36.f;
};

void drawBottomFadeOverlay(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const BottomFadeOverlayVisual*>(vp);
  const float h = std::min(v.fade_h, v.bounds.h);
  if (h <= 0.5f) return;
  const el::Rect strip{v.bounds.x, v.bounds.bottom() - h, v.bounds.w, h};
  cv.fillRectGradient(strip, el::LinearGradient::vertical(strip, v.bg.withAlpha(0.f), v.bg));
}

struct BoundedScrollState {
  el::NodeRef scroll_ref;
  el::NodeRef content_ref;
};

struct BoundedScrollOverlayVisual : el::VisualBase {
  std::shared_ptr<BoundedScrollState> state;
  bool edge_fade = false;
  el::Color bg;
  float fade_h = 24.f;
};

void drawBoundedScrollOverlay(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const BoundedScrollOverlayVisual*>(vp);
  if (!v.state || !v.edge_fade) return;
  const float view_h = v.bounds.h;
  if (view_h <= 2.f) return;
  el::Rect content_rect{};
  const bool has_content = v.state->content_ref.valid() && el::nodeRect(v.state->content_ref, &content_rect);
  const float content_h = has_content ? content_rect.h : 0.f;
  if (content_h <= view_h + 1.f) return;
  const float scroll_top = v.state->scroll_ref.valid() ? el::nodeScrollOffset(v.state->scroll_ref) : 0.f;
  const float h = std::min(v.fade_h, view_h * 0.4f);
  if (h <= 0.5f) return;

  if (scroll_top > 1.f) {
    const el::Rect top_r{v.bounds.x, v.bounds.y, v.bounds.w, h};
    cv.fillRectGradient(top_r, el::LinearGradient::vertical(top_r, v.bg, v.bg.withAlpha(0.f)));
  }
  if (scroll_top < (content_h - view_h - 1.f)) {
    const el::Rect bot_r{v.bounds.x, v.bounds.bottom() - h, v.bounds.w, h};
    cv.fillRectGradient(bot_r, el::LinearGradient::vertical(bot_r, v.bg.withAlpha(0.f), v.bg));
  }
}

// 拖拽分隔条绘制：静止态可选 1px 发丝线，悬停/拖拽时居中渐显柔和指示条
struct DragSplitterVisual : el::VisualBase {
  el::Color resting_line;
  el::Color grip_color;
  bool show_resting = false;
  bool show_grip = true;
  bool dragging = false;
};

void drawDragSplitter(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const DragSplitterVisual*>(vp);
  const float cx = v.bounds.x + v.bounds.w * 0.5f;
  if (v.show_resting && v.resting_line.a() > 0) {
    cv.drawLine({cx, v.bounds.y}, {cx, v.bounds.bottom()}, v.resting_line, 0.5f);
  }
  if (!v.show_grip) return;
  const float t = v.dragging ? 1.f : std::clamp(v.hoverT, 0.f, 1.f);
  if (t > 0.01f && v.grip_color.a() > 0) {
    const el::Rect bar{cx - 1.f, v.bounds.y + 8.f, 2.f, std::max(0.f, v.bounds.h - 16.f)};
    el::LinearGradient grad;
    grad.start = {bar.x, bar.y};
    grad.end = {bar.x, bar.bottom()};
    const el::Color clear = v.grip_color.withAlpha(0.f);
    const el::Color peak = v.grip_color.withAlpha((static_cast<float>(v.grip_color.a()) / 255.f) * t);
    grad.stops[0] = {0.f, clear};
    grad.stops[1] = {0.35f, peak};
    grad.stops[2] = {0.65f, peak};
    grad.stops[3] = {1.f, clear};
    grad.count = 4;
    cv.fillRectGradient(bar, grad);
  }
}

// Windows 11 标题栏窗口控制按钮视觉数据（关闭按钮悬停渐变为系统红 + 白图标）
struct WinCaptionBtnVisual : el::VisualBase {
  el::Color hover_bg;
  el::Color icon_rest;
  el::Color icon_hover;
  DshIcon icon = DshIcon::WinMinimize;
  bool is_close = false;
};

void drawWinCaptionBtn(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const WinCaptionBtnVisual*>(vp);
  const float t = std::clamp(v.hoverT, 0.f, 1.f);
  if (t > 0.01f) {
    const el::Color bg = el::Color(v.hover_bg.argb).withAlpha((static_cast<float>(v.hover_bg.a()) / 255.f) * t);
    cv.fillRect(v.bounds, bg);
  }
  const el::Color fg = v.is_close ? v.icon_rest.mix(v.icon_hover, t) : v.icon_rest;
  // 统一锚定到按钮整数中心像素，所有 1px 描边落在 0.5 像素中心，确保最小化/最大化/还原/关闭严格对齐且外框等大（10×10）
  const float px = std::floor(v.bounds.x + v.bounds.w * 0.5f);
  const float py = std::floor(v.bounds.y + v.bounds.h * 0.5f);

  DshIcon icon = v.icon;
  if (icon == DshIcon::WinMaximize || icon == DshIcon::WinRestore) {
    icon = el::windowIsMaximized() ? DshIcon::WinRestore : DshIcon::WinMaximize;
  }

  if (icon == DshIcon::WinMinimize) {
    cv.drawLine({px - 5.f, py + 0.5f}, {px + 5.f, py + 0.5f}, fg, 1.f);
  } else if (icon == DshIcon::WinMaximize) {
    cv.strokeRoundRect({px - 4.5f, py - 4.5f, 9.f, 9.f}, 1.f, fg, 1.f);
  } else if (icon == DshIcon::WinRestore) {
    // 前框 8×8（[px-5, px+3]×[py-3, py+5]），后框向右上偏移 2px 并带匹配圆角，总外框与最大化同为 10×10
    cv.strokeRoundRect({px - 4.5f, py - 2.5f, 7.f, 7.f}, 1.f, fg, 1.f);
    el::Path back;
    back.moveTo(px - 2.5f, py - 2.5f)
        .lineTo(px - 2.5f, py - 3.5f)
        .cubicTo(px - 2.5f, py - 4.05f, px - 2.05f, py - 4.5f, px - 1.5f, py - 4.5f)
        .lineTo(px + 3.5f, py - 4.5f)
        .cubicTo(px + 4.05f, py - 4.5f, px + 4.5f, py - 4.05f, px + 4.5f, py - 3.5f)
        .lineTo(px + 4.5f, py + 1.5f)
        .cubicTo(px + 4.5f, py + 2.05f, px + 4.05f, py + 2.5f, px + 3.5f, py + 2.5f)
        .lineTo(px + 2.5f, py + 2.5f);
    cv.strokePath(back, fg, 1.f);
  } else if (icon == DshIcon::WinClose) {
    cv.drawLine({px - 4.5f, py - 4.5f}, {px + 4.5f, py + 4.5f}, fg, 1.05f);
    cv.drawLine({px + 4.5f, py - 4.5f}, {px - 4.5f, py + 4.5f}, fg, 1.05f);
  }
}

}  // namespace

bool containsInsensitiveW(std::wstring_view haystack, std::wstring_view needle) {
  if (needle.empty()) return true;
  auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                        [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); });
  return it != haystack.end();
}

bool handleTitleBarDragOrMaximize(el::State<double> last_drag_click, el::Event& ev) {
  if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
  const double now = el::animationNowMs();
  if (now - last_drag_click.peek() < 400.0) {
    el::windowToggleMaximize();
    last_drag_click.set(0.0);
  } else {
    last_drag_click.set(now);
    el::windowBeginDrag();
  }
  ev.stop();
  return true;
}

namespace {
float g_live_left_w = -1.f;
float g_live_right_w = -1.f;
}  // namespace

void setLiveAnimatedPanelWidths(float left_w, float right_w) noexcept {
  g_live_left_w = left_w;
  g_live_right_w = right_w;
}

el::ImageHandle resolveMarkdownImageCached(const std::shared_ptr<AppController>& ctrl,
                                           std::wstring_view url,
                                           std::wstring* local_path_out) {
  if (!ctrl || url.empty()) return {};
  return ctrl->markdownImageCache().resolve(url, ctrl->activeWorkspacePath(), local_path_out);
}

uint64_t markdownImageCacheVersion(const std::shared_ptr<AppController>& ctrl) noexcept {
  return ctrl ? ctrl->markdownImageCache().version() : 0u;
}

float resolveCenterPaneWidth(const std::shared_ptr<AppController>& ctrl) {
  const float win_w = el::currentWindow() ? el::currentWindow()->size().w : 1440.f;
  const float left_w = (g_live_left_w >= 0.f) ? g_live_left_w
                                              : (ctrl->isSidebarOpen() ? ctrl->sidebarWidth() : 0.f);
  const float right_w = (g_live_right_w >= 0.f) ? g_live_right_w
                                                : (ctrl->isDockOpen() ? ctrl->dockWidth() : 0.f);
  return std::max(320.f, win_w - left_w - right_w);
}

float stepSmoothTransition(const std::shared_ptr<SmoothTransition>& st,
                           float desired,
                           double duration_ms,
                           bool snap) {
  if (!st) return desired;
  const double now = el::animationNowMs();
  if (!st->initialized || snap || el::isReducedMotion()) {
    st->initialized = true;
    st->value = st->from = st->target = desired;
    st->active = false;
    return st->value;
  }
  if (std::abs(desired - st->target) > 0.001f) {
    st->from = st->value;
    st->target = desired;
    st->start_ms = now;
    st->duration_ms = std::max(1.0, duration_ms);
    st->active = true;
  }
  if (st->active) {
    const float raw = static_cast<float>(std::clamp((now - st->start_ms) / st->duration_ms, 0.0, 1.0));
    const float eased = el::ease(el::Easing::EaseInOut, raw);
    st->value = st->from + (st->target - st->from) * eased;
    if (raw >= 1.0f) {
      st->value = st->target;
      st->active = false;
    } else if (!st->tick_scheduled) {
      st->tick_scheduled = true;
      std::weak_ptr<SmoothTransition> weak = st;
      el::postDelayed(0.0, [weak]() {
        if (auto locked = weak.lock()) {
          locked->tick_scheduled = false;
          if (locked->active) el::requestCompose();
        }
      });
    }
  }
  return st->value;
}

void renderAnimatedChevron(bool open, float size, el::Color color, el::ui::MemoCallSite site) {
  el::ui::Key(site.id ^ 0x4348564E00000000ULL, [&]() {
    auto st = el::ui::UseMemo<std::shared_ptr<SmoothTransition>>(
        1u, []() { return std::make_shared<SmoothTransition>(); });
    const float deg = stepSmoothTransition(st, open ? 180.f : 0.f, 120.0);
    el::ui::Box(el::Mod().rotate(deg).transformOrigin(0.5f, 0.5f),
                [&]() { renderVecIcon(L"chevron-down", size, color); });
  });
}

float resolveChatContentWidth(const std::shared_ptr<AppController>& ctrl) {
  const float pane_w = resolveCenterPaneWidth(ctrl);
  constexpr float kContentMin = 640.f;
  constexpr float kContentEdgeBudget = 176.f;
  const float max_w = std::max(kContentMin, pane_w - kContentEdgeBudget);
  const float preferred = ctrl ? ctrl->chatContentWidth() : 0.f;
  if (preferred > 0.f) {
    return std::min(std::clamp(preferred, kContentMin, max_w), std::max(280.f, pane_w - 64.f));
  }
  const float adaptive = std::clamp(pane_w * 0.64f, 680.f, 880.f);
  return std::min(adaptive, std::max(280.f, pane_w - 64.f));
}

void renderCenteredColumn(const std::shared_ptr<AppController>& ctrl,
                          float max_w,
                          float horiz_pad,
                          float gap,
                          el::Slot content) {
  const float pane_w = resolveCenterPaneWidth(ctrl);
  const float avail_w = std::max(280.f, pane_w - horiz_pad);
  const float col_w = std::min(max_w, avail_w);

  el::ui::Column(
      el::Mod().fillMaxWidth().alignItems(el::Align::Center),
      [&]() {
        // 对齐原版 ChatView.module.css .column（width: 100%; max-width）：交叉轴按 min(父可用宽, col_w) 居中且窄屏平滑收缩不溢出
        el::ui::Column(
            el::Mod().fillMaxWidth().maxSize(col_w, el::kInfinity).gapSize(gap),
            std::move(content));
      });
}

void renderHoverSurface(el::LayoutKind layout,
                        el::Modifier mod,
                        el::Color rest_bg,
                        el::Color hover_bg,
                        float radius,
                        el::Color border_col,
                        float border_w,
                        el::EventFn on_event,
                        el::Slot content,
                        el::Color active_bg,
                        bool focusable,
                        bool disabled) {
  auto vis = std::make_shared<HoverSurfaceVisual>();
  vis->rest_bg = rest_bg;
  vis->hover_bg = disabled ? rest_bg : hover_bg;
  vis->active_bg = disabled ? el::Color(0u) : active_bg;
  vis->border_col = border_col;
  vis->border_w = border_w;
  vis->radius = radius;

  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Box;
  spec.layout = layout;
  spec.visual = vis;
  spec.draw = drawHoverSurface;
  spec.interactionPaint = disabled ? el::InteractionPaintPolicy::None : el::InteractionPaintPolicy::Animated;
  spec.hitTestable = true;
  spec.focusable = !disabled && focusable;
  if (disabled) {
    // 禁用态拦截点击防止穿透父容器，且不驱动悬停/按压动画
    spec.onEvent = [](el::Event& ev) {
      if (ev.type == el::EventType::PointerDown || ev.type == el::EventType::PointerUp) {
        ev.stop();
        return true;
      }
      return false;
    };
  } else {
    // 无自定义事件时挂载空观察回调，保证引擎悬停链路停留在当前节点并驱动 hoverT 平滑高亮
    spec.onEvent = on_event ? std::move(on_event) : el::EventFn([](el::Event&) { return false; });
  }
  if (!disabled && focusable && !(mod.set & el::kModRadius) && radius > 0.f) {
    mod.radius(radius);
  }
  el::Emit(spec, std::move(mod), std::move(content));
}

void renderWindowCaptionButtons(const DshPalette& pal) {
  auto winBtn = [&](uint64_t key, DshIcon icon, bool is_close, std::function<void()> fn) {
    el::ui::Key(key, [&]() {
      auto vis = std::make_shared<WinCaptionBtnVisual>();
      vis->icon = icon;
      vis->is_close = is_close;
      vis->hover_bg = is_close ? el::Color(0xFFE81123u) : pal.bg_hover;
      vis->icon_rest = pal.text_secondary;
      vis->icon_hover = el::Color(0xFFFFFFFFu);

      el::EmitSpec spec;
      spec.kind = el::ComponentKind::Box;
      spec.layout = el::LayoutKind::Leaf;
      spec.visual = vis;
      spec.draw = drawWinCaptionBtn;
      spec.interactionPaint = el::InteractionPaintPolicy::Animated;
      spec.hitTestable = true;
      spec.onEvent = el::ui::makeClickHandler(std::move(fn));
      el::Emit(spec, el::Mod().fixedWidth(46.f).fixedHeight(40.f));
    });
  };

  el::ui::Row(el::Mod().fixedHeight(40.f).alignItems(el::Align::Center), [&]() {
    winBtn(0xCA9701u, DshIcon::WinMinimize, false, []() { el::windowMinimize(); });
    winBtn(0xCA9702u, el::windowIsMaximized() ? DshIcon::WinRestore : DshIcon::WinMaximize, false,
           []() { el::windowToggleMaximize(); });
    winBtn(0xCA9703u, DshIcon::WinClose, true, []() { el::windowClose(); });
  });
}

void renderWindowsTitleBar(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           el::State<double> last_drag_click) {
  auto saved_focus = el::ui::UseState<uint32_t>(0u);
  el::ui::Row(
      el::Mod()
          .fillMaxWidth()
          .fixedHeight(40.f)
          .background(pal.bg_sidebar)
          .padding(12.f, 0.f, 0.f, 0.f)
          .gapSize(8.f)
          .alignItems(el::Align::Center),
      [last_drag_click](el::Event& ev) { return handleTitleBarDragOrMaximize(last_drag_click, ev); },
      [&]() {
        // 左侧固定 28×28 侧栏展开/收起按钮（对齐原版 SidebarRoot.module.css left: 12px + 快捷键键帽 Tooltip）
        el::ui::Key(0x54425342u, [&]() {
          const bool show_update_badge = !ctrl->isSidebarOpen() && hasDesktopUpdateBadge(ctrl);
          std::wstring toggle_tip(
              ctrl->isSidebarOpen() ? ctrl->tr(L"收起侧边栏", L"Collapse sidebar")
                                    : ctrl->tr(L"展开侧边栏", L"Open sidebar"));
          if (show_update_badge) {
            const std::wstring upd_detail = formatDesktopUpdateDetail(ctrl);
            if (!upd_detail.empty()) {
              toggle_tip += L"\n" + upd_detail;
            }
          }
          renderDshTooltip(
              toggle_tip,
              el::Placement::BelowStart,
              [&]() {
                el::ui::Stack(el::Mod().fixedWidth(28.f).fixedHeight(28.f), [&]() {
                  renderSmallIconBtn(
                      28.f,
                      [&]() { renderDshIcon(DshIcon::PanelLeft, 16.f, pal.text_secondary); },
                      [ctrl]() { ctrl->toggleSidebar(); });
                  if (show_update_badge) {
                    el::EmitSpec badge_wrap;
                    badge_wrap.kind = el::ComponentKind::Box;
                    badge_wrap.layout = el::LayoutKind::Row;
                    badge_wrap.hitTestable = false;
                    el::Emit(badge_wrap,
                             el::Mod()
                                 .fillMaxSize()
                                 .padding(0.f, 2.f, 2.f, 0.f)
                                 .justifyContent(el::Justify::End)
                                 .alignItems(el::Align::Start),
                             [&]() {
                               el::ui::Box(el::Mod().fixedWidth(6.f).fixedHeight(6.f).radius(3.f).background(pal.accent));
                             });
                  }
                });
              },
              formatShortcutDisplay(ctrl->config(), "workbench.toggleSidebar"), 450);
        });

        // 侧栏收起时，按原版 Windows 标题栏规范在 left: 48px 位置提供「新会话」快捷按钮
        if (!ctrl->isSidebarOpen()) {
          el::ui::Key(0x54424E57u, [&]() {
            renderDshTooltip(
                ctrl->tr(L"新会话", L"New session"),
                el::Placement::BelowStart,
                [&]() {
                  renderSmallIconBtn(
                      28.f,
                      [&]() { renderDshIcon(DshIcon::NewChat, 16.f, pal.text_secondary); },
                      [ctrl]() { ctrl->createNewSession(); });
                },
                formatShortcutDisplay(ctrl->config(), "session.new"), 450);
          });
        }

        // 对齐原版 Windows 标题栏菜单条（preload-menu.ts）：应用 / 编辑
        auto sendEditChord = [](uint16_t vk, bool with_ctrl) {
#ifdef _WIN32
          el::postDelayed(0.03, [vk, with_ctrl]() {
            INPUT inputs[4]{};
            UINT count = 0;
            if (with_ctrl) {
              inputs[count].type = INPUT_KEYBOARD;
              inputs[count].ki.wVk = VK_CONTROL;
              ++count;
            }
            inputs[count].type = INPUT_KEYBOARD;
            inputs[count].ki.wVk = vk;
            ++count;
            inputs[count].type = INPUT_KEYBOARD;
            inputs[count].ki.wVk = vk;
            inputs[count].ki.dwFlags = KEYEVENTF_KEYUP;
            ++count;
            if (with_ctrl) {
              inputs[count].type = INPUT_KEYBOARD;
              inputs[count].ki.wVk = VK_CONTROL;
              inputs[count].ki.dwFlags = KEYEVENTF_KEYUP;
              ++count;
            }
            SendInput(count, inputs, sizeof(INPUT));
          });
#else
          (void)vk;
          (void)with_ctrl;
#endif
        };

        auto renderCaptionMenuBtn = [&](std::wstring_view label,
                                        const std::vector<el::ui::DropdownItem>& items,
                                        std::function<void(std::wstring)> on_cmd,
                                        std::function<std::wstring(const std::wstring&)> shortcut_of) {
          auto menu_open = el::ui::UseState(false);
          el::ui::DropdownProps dp;
          dp.items = &items;
          dp.placement = el::Placement::BelowStart;
          dp.minWidth = 220.f;
          dp.onVisibleChange = [menu_open](bool open) mutable { menu_open.set(open); };
          dp.itemSlot = [pal, shortcut_of = std::move(shortcut_of)](const el::ui::DropdownItem& item) {
            el::ui::Row(
                el::Mod()
                    .fillMaxWidth()
                    .fillMaxHeight()
                    .padding(8.f, 0.f)
                    .gapSize(16.f)
                    .alignItems(el::Align::Center),
                [&]() {
                  el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
                  mf.size = 13.f;
                  el::ui::TextProps tp{item.label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                  tp.fontSpec = &mf;
                  tp.wrap = false;
                  tp.maxLines = 1;
                  el::ui::Text(tp, el::Mod().growWeight(1.f));
                  const std::wstring sc = shortcut_of ? shortcut_of(item.key) : std::wstring{};
                  if (!sc.empty()) {
                    el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                    sf.size = 11.5f;
                    el::ui::TextProps sp{sc, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                    sp.fontSpec = &sf;
                    sp.wrap = false;
                    sp.maxLines = 1;
                    el::ui::Text(sp);
                  }
                });
          };
          dp.onCommand = std::move(on_cmd);
          el::ui::Dropdown(dp, [&]() {
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod()
                    .fixedHeight(28.f)
                    .padding(10.f, 0.f)
                    .alignItems(el::Align::Center)
                    .cursorShape(el::CursorShape::Hand),
                menu_open.get() ? pal.bg_hover : el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                [saved_focus](el::Event& ev) mutable {
                  // 在 PointerDown 抢占焦点前的悬停瞬间快照当前输入焦点，确保「编辑」菜单可精准归还焦点
                  if (ev.type == el::EventType::PointerEnter) {
                    const uint32_t fid = el::focusedNodeId();
                    if (fid != 0u) saved_focus.set(fid);
                  }
                  return false;
                },
                [&]() {
                  el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
                  mf.size = 14.f;
                  el::ui::TextProps tp{label, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                  tp.fontSpec = &mf;
                  el::ui::Text(tp);
                });
          });
        };

        el::ui::Row(el::Mod().gapSize(2.f).alignItems(el::Align::Center), [&]() {
          static thread_local std::vector<el::ui::DropdownItem> app_items;
          app_items = {
              {L"new_session", std::wstring(ctrl->tr(L"新会话", L"New Session"))},
              {L"settings", std::wstring(ctrl->tr(L"设置…", L"Settings…")), {}, false, true},
              {L"check_updates", std::wstring(ctrl->tr(L"检查更新…", L"Check for Updates…")), {}, false, true},
              {L"shortcuts", std::wstring(ctrl->tr(L"快捷键速查", L"Keyboard Shortcuts"))},
              {L"toggle_theme",
               std::wstring(ctrl->isDarkTheme() ? ctrl->tr(L"切换到浅色主题", L"Switch to Light Theme")
                                                : ctrl->tr(L"切换到深色主题", L"Switch to Dark Theme")),
               {}, false, true},
              {L"quit", std::wstring(ctrl->tr(L"退出 DeepSeek Harness", L"Quit DeepSeek Harness")),
               {}, false, true},
          };
          el::ui::Key(0x54424D01u, [&]() {
            renderCaptionMenuBtn(
                ctrl->tr(L"应用", L"Application"),
                app_items,
                [ctrl](std::wstring cmd) {
                  if (cmd == L"new_session") ctrl->createNewSession();
                  else if (cmd == L"settings") ctrl->setSettingsOpen(true);
                  else if (cmd == L"check_updates") ctrl->openUpdatePrompt(true);
                  else if (cmd == L"shortcuts") ctrl->setShortcutsModalOpen(true);
                  else if (cmd == L"toggle_theme") ctrl->toggleDarkTheme();
                  else if (cmd == L"quit") el::windowClose();
                },
                [ctrl](const std::wstring& k) -> std::wstring {
                  if (k == L"new_session") return formatShortcutDisplay(ctrl->config(), "session.new");
                  if (k == L"settings") return formatShortcutDisplay(ctrl->config(), "workbench.toggleSettings");
                  if (k == L"shortcuts") return formatShortcutDisplay(ctrl->config(), "shortcuts.open");
                  if (k == L"quit") return L"Alt+F4";
                  return {};
                });
          });

          static thread_local std::vector<el::ui::DropdownItem> edit_items;
          edit_items = {
              {L"undo", std::wstring(ctrl->tr(L"撤销", L"Undo"))},
              {L"redo", std::wstring(ctrl->tr(L"重做", L"Redo"))},
              {L"cut", std::wstring(ctrl->tr(L"剪切", L"Cut")), {}, false, true},
              {L"copy", std::wstring(ctrl->tr(L"复制", L"Copy"))},
              {L"paste", std::wstring(ctrl->tr(L"粘贴", L"Paste"))},
              {L"delete", std::wstring(ctrl->tr(L"删除", L"Delete"))},
              {L"select_all", std::wstring(ctrl->tr(L"全选", L"Select All")), {}, false, true},
          };
          el::ui::Key(0x54424D02u, [&]() {
            renderCaptionMenuBtn(
                ctrl->tr(L"编辑", L"Edit"),
                edit_items,
                [saved_focus, sendEditChord](std::wstring cmd) {
                  if (const uint32_t fid = saved_focus.peek(); fid != 0u) {
                    el::requestFocusById(fid, false);
                  }
                  if (cmd == L"undo") sendEditChord('Z', true);
                  else if (cmd == L"redo") sendEditChord('Y', true);
                  else if (cmd == L"cut") sendEditChord('X', true);
                  else if (cmd == L"copy") sendEditChord('C', true);
                  else if (cmd == L"paste") sendEditChord('V', true);
                  else if (cmd == L"delete") sendEditChord(0x2Eu /* VK_DELETE */, false);
                  else if (cmd == L"select_all") sendEditChord('A', true);
                },
                [](const std::wstring& k) -> std::wstring {
                  if (k == L"undo") return L"Ctrl+Z";
                  if (k == L"redo") return L"Ctrl+Y";
                  if (k == L"cut") return L"Ctrl+X";
                  if (k == L"copy") return L"Ctrl+C";
                  if (k == L"paste") return L"Ctrl+V";
                  if (k == L"select_all") return L"Ctrl+A";
                  return {};
                });
          });
        });

        // 中间弹性拖拽区
        el::ui::Box(el::Mod().growWeight(1.f).fillMaxHeight());

        // 右侧 Windows 11 原生规格窗口控制按钮组
        renderWindowCaptionButtons(pal);
      });
}

void renderRoundedCanvasFrame(const DshPalette& pal, bool round_top_left, el::Slot content) {
  auto vis = std::make_shared<RoundedCanvasVisual>();
  vis->canvas_bg = pal.bg_canvas;
  vis->chrome_bg = pal.bg_sidebar;
  vis->radius = 16.f;
  vis->round_top_left = round_top_left;

  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Box;
  spec.layout = el::LayoutKind::Row;
  spec.visual = vis;
  spec.draw = drawRoundedCanvasBg;
  spec.drawOver = drawRoundedCanvasOverlay;
  spec.hitTestable = true;  // 保持可命中，避免阻断主内容区 VirtualList 滚动条拖拽
  el::Emit(spec, el::Mod().growWeight(1.f).fillMaxHeight().clipContent(), std::move(content));
}

void renderVerticalDragSplitter(const DshPalette& pal,
                                bool show_resting_line,
                                float current_width,
                                bool drag_grows_left,
                                std::function<void(float)> on_width_change,
                                bool show_hover_grip,
                                float hit_width,
                                float offset_x) {
  auto dragging = el::ui::UseState(false);
  auto start_x = el::ui::UseState(0.f);
  auto start_w = el::ui::UseState(0.f);

  auto vis = std::make_shared<DragSplitterVisual>();
  vis->resting_line = pal.border_l4;
  vis->grip_color = pal.text_muted;
  vis->show_resting = show_resting_line;
  vis->show_grip = show_hover_grip;
  vis->dragging = dragging.get();

  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Box;
  spec.layout = el::LayoutKind::Leaf;
  spec.visual = vis;
  // 在 Stack 中作为 Leaf 子节点时也撑满父容器高度（宽度由 fixedWidth(hit_width) 决定）
  spec.measure = [](const void*, const el::Constraints& c) -> el::Size {
    return {0.f, std::isfinite(c.maxH) ? c.maxH : 0.f};
  };
  spec.draw = drawDragSplitter;
  spec.interactionPaint = show_hover_grip ? el::InteractionPaintPolicy::Animated : el::InteractionPaintPolicy::None;
  spec.hitTestable = true;
  spec.onEvent = [dragging, start_x, start_w, current_width, drag_grows_left,
                  cb = std::move(on_width_change)](el::Event& ev) mutable -> bool {
    if (ev.type == el::EventType::PointerDown && ev.button == 0) {
      dragging.set(true);
      // 必须使用窗口绝对坐标 windowPos.x，避免分隔条随宽度移动后局部坐标 pos.x 产生反馈振荡抖动
      start_x.set(ev.windowPos.x);
      start_w.set(current_width);
      ev.stop();
      return true;
    }
    if (ev.type == el::EventType::PointerMove && dragging.peek()) {
      const float dx = ev.windowPos.x - start_x.peek();
      const float next = std::round(drag_grows_left ? (start_w.peek() - dx) : (start_w.peek() + dx));
#ifdef _WIN32
      // 用 GetAsyncKeyState 实时探测主鼠标键状态（遵循左手鼠标键位交换；跨 WebView2 丢 PointerUp 时可靠收口）
      const int primary_vk = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
      if ((GetAsyncKeyState(primary_vk) & 0x8000) == 0) {
        dragging.set(false);
        AppController::splitterLiveDraggingFlag() = false;
        if (cb) cb(current_width);
        ev.stop();
        return true;
      }
#endif
      // 拖拽过程中仅实时更新布局宽度，松手时统一持久化一次，避免高频写盘
      AppController::splitterLiveDraggingFlag() = true;
      if (cb) cb(next);
      AppController::splitterLiveDraggingFlag() = false;
      ev.stop();
      return true;
    }
    if (ev.type == el::EventType::PointerUp && dragging.peek()) {
      dragging.set(false);
      // 失焦取消拖拽时引擎派发哨兵坐标（< -1e5），还原起始宽度且不触发配置写盘
      if (ev.windowPos.x < -1e5f) {
        AppController::splitterLiveDraggingFlag() = true;
        if (cb) cb(start_w.peek());
        AppController::splitterLiveDraggingFlag() = false;
      } else {
        const float dx = ev.windowPos.x - start_x.peek();
        const float next = std::round(drag_grows_left ? (start_w.peek() - dx) : (start_w.peek() + dx));
        AppController::splitterLiveDraggingFlag() = false;
        if (cb) cb(next);
      }
      ev.stop();
      return true;
    }
    return false;
  };
  el::Modifier mod = el::Mod().fixedWidth(hit_width).fillMaxHeight().cursorShape(el::CursorShape::SizeWE);
  if (offset_x != 0.f) mod.translate(offset_x, 0.f);
  el::Emit(spec, std::move(mod));
}

void renderVerticalFadeMask(el::Color top_color, el::Color bottom_color, float height) {
  auto vis = std::make_shared<VerticalFadeVisual>();
  vis->top_col = top_color;
  vis->bot_col = bottom_color;

  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Box;
  spec.layout = el::LayoutKind::Leaf;
  spec.visual = vis;
  spec.draw = drawVerticalFade;
  spec.hitTestable = false;
  spec.inert = true;
  el::Emit(spec, el::Mod().fillMaxWidth().fixedHeight(height));
}

void renderBottomFadeOverlay(el::Color bg_color, float height) {
  auto vis = std::make_shared<BottomFadeOverlayVisual>();
  vis->bg = bg_color;
  vis->fade_h = height;

  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Box;
  spec.layout = el::LayoutKind::Leaf;
  spec.visual = vis;
  spec.measure = [](const void*, const el::Constraints& c) -> el::Size {
    return {std::isfinite(c.maxW) ? c.maxW : 0.f, std::isfinite(c.maxH) ? c.maxH : 0.f};
  };
  spec.draw = drawBottomFadeOverlay;
  spec.hitTestable = false;
  spec.inert = true;
  el::Emit(spec, el::Mod().fillMaxSize());
}

el::NodeRef renderBoundedScrollContainer(float max_h,
                                         bool edge_fade,
                                         el::Color fade_bg,
                                         float fade_h,
                                         float content_right_pad,
                                         float content_gap,
                                         el::Slot content,
                                         el::ui::MemoCallSite site) {
  el::NodeRef scroll_ref{};
  el::ui::Key(site.id ^ 0xB05C0000ULL, [&]() {
    auto st = el::ui::UseMemo<std::shared_ptr<BoundedScrollState>>(
        1u, []() { return std::make_shared<BoundedScrollState>(); });

    auto vis = std::make_shared<BoundedScrollOverlayVisual>();
    vis->state = st;
    vis->edge_fade = edge_fade;
    vis->bg = fade_bg;
    vis->fade_h = fade_h;

    el::EmitSpec sspec;
    sspec.kind = el::ComponentKind::Box;
    sspec.layout = el::LayoutKind::Scroll;
    sspec.scroll.axis = el::Orientation::Vertical;
    sspec.scroll.showBar = true;
    sspec.visual = vis;
    sspec.drawOver = drawBoundedScrollOverlay;
    sspec.hitTestable = true;

    // 依赖 elcpp measureScroll 原生 maxHeight 自适应贴合语义：首帧即得精确高度，零二次重组跳动
    scroll_ref = el::Emit(sspec, el::Mod().fillMaxWidth().maxSize(10000.f, max_h), [&]() {
      el::EmitSpec cspec;
      cspec.kind = el::ComponentKind::Box;
      cspec.layout = el::LayoutKind::Column;
      cspec.hitTestable = true;
      st->content_ref = el::Emit(
          cspec,
          el::Mod().fillMaxWidth().padding(0.f, 0.f, content_right_pad, 0.f).gapSize(content_gap),
          std::move(content));
    });
    st->scroll_ref = scroll_ref;
  });
  return scroll_ref;
}

void renderSmallIconBtn(float box_sz,
                        el::Slot icon_slot,
                        std::function<void()> onClick,
                        bool active,
                        float radius) {
  const bool dark = el::Tok::color(el::Tk::kColorBgPage).r() < 40;
  const DshPalette& pal = dshPalette(dark);
  const bool clickable = static_cast<bool>(onClick);
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod()
          .fixedWidth(box_sz)
          .fixedHeight(box_sz)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center)
          .cursorShape(clickable ? el::CursorShape::Hand : el::CursorShape::Arrow),
      active ? pal.bg_hover : el::Color(0u),
      clickable ? pal.bg_hover : (active ? pal.bg_hover : el::Color(0u)),
      radius,
      el::Color(0u),
      0.f,
      clickable ? el::ui::makeActivatableHandler(std::move(onClick)) : el::EventFn{},
      std::move(icon_slot),
      clickable ? pal.bg_active : el::Color(0u),
      clickable,
      !clickable);
}

void renderRowInlineIconBtn(float box_sz,
                            DshIcon icon,
                            float icon_sz,
                            el::Color rest_col,
                            el::Color hover_col,
                            std::function<void()> onClick) {
  auto hovered = el::ui::UseState(false);
  const bool clickable = static_cast<bool>(onClick);
  el::EventFn act_fn = clickable ? el::ui::makeActivatableHandler(std::move(onClick)) : el::EventFn{};

  el::ui::Scope([&]() {
    const el::Color fg = (clickable && hovered.get()) ? hover_col : rest_col;
    el::EmitSpec spec;
    spec.kind = el::ComponentKind::Box;
    spec.layout = el::LayoutKind::Row;
    spec.hitTestable = clickable;
    spec.focusable = clickable;
    if (clickable) {
      spec.onEvent = [hovered, act_fn = std::move(act_fn)](el::Event& ev) mutable {
        if (ev.type == el::EventType::PointerEnter) {
          hovered.set(true);
          return false;
        }
        if (ev.type == el::EventType::PointerLeave || ev.type == el::EventType::FocusOut) {
          if (hovered.peek()) hovered.set(false);
          return false;
        }
        return act_fn ? act_fn(ev) : false;
      };
    }
    el::Emit(
        spec,
        el::Mod()
            .fixedWidth(box_sz)
            .fixedHeight(box_sz)
            .radius(6.f)
            .alignItems(el::Align::Center)
            .justifyContent(el::Justify::Center)
            .cursorShape(clickable ? el::CursorShape::Hand : el::CursorShape::Arrow),
        [&]() { renderDshIcon(icon, icon_sz, fg); });
  });
}

void renderShortcutKeycap(std::wstring_view shortcut, bool on_dark_tooltip) {
  if (shortcut.empty()) return;
  const bool dark = el::Theme::current().dark();
  const el::Color bg = on_dark_tooltip
                           ? el::Color(0x2EFFFFFFu)
                           : (dark ? el::Color(0x1EFFFFFFu) : el::Color(0x0F000000u));
  const el::TokenId fg_tok = on_dark_tooltip ? el::Tk::kTooltipText : el::Tk::kColorTextPlaceholder;
  el::ui::Row(
      el::Mod()
          .fixedHeight(on_dark_tooltip ? 16.f : 18.f)
          .padding(on_dark_tooltip ? 4.f : 5.f, 0.f)
          .radius(4.f)
          .background(bg)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center),
      [&]() {
        el::FontSpec kf = el::Tok::font(el::Tk::kFontBase);
        kf.size = 11.f;
        kf.weight = 400;
        kf.lineHeight = 0.f;
        el::ui::TextProps kp{shortcut, el::Tk::kFontBase, fg_tok};
        kp.fontSpec = &kf;
        kp.wrap = false;
        el::ui::Text(kp);
      });
}

void renderDshTooltip(std::wstring_view label,
                      el::Placement placement,
                      el::Slot child,
                      std::wstring_view shortcut,
                      int delay_ms,
                      bool disabled) {
  el::ui::TooltipProps tip;
  tip.text = label;
  tip.placement = placement;
  tip.showAfter = delay_ms;
  tip.showArrow = false;
  tip.triggerFocus = true;
  tip.effect = el::ui::TooltipEffect::Dark;
  tip.disabled = disabled;

  if (!shortcut.empty()) {
    const std::wstring lbl_copy(label);
    const std::wstring key_copy(shortcut);
    tip.content = [lbl_copy, key_copy]() {
      el::ui::Row(
          el::Mod().gapSize(8.f).alignItems(el::Align::Center),
          [&]() {
            if (!lbl_copy.empty()) {
              el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
              lf.size = 13.f;
              lf.weight = 400;
              lf.lineHeight = 20.f;
              el::ui::TextProps lp{lbl_copy, el::Tk::kFontBase, el::Tk::kTooltipText};
              lp.fontSpec = &lf;
              lp.wrap = false;
              el::ui::Text(lp);
            }
            renderShortcutKeycap(key_copy, true);
          });
    };
  }
  el::ui::Tooltip(tip, std::move(child));
}

void renderCopyFeedbackIconBtn(const std::shared_ptr<AppController>& ctrl,
                               std::wstring text_to_copy,
                               std::wstring_view tip_copy,
                               std::wstring_view tip_copied,
                               float box_sz,
                               float icon_sz,
                               el::Color rest_col,
                               el::Color hover_col,
                               el::Color copied_col,
                               double feedback_sec) {
  auto copied_until = el::ui::UseState<double>(0.0);
  const bool is_copied = copied_until.get() > el::animationNowMs();
  renderDshTooltip(is_copied ? tip_copied : tip_copy, el::Placement::BelowCenter, [&]() {
    renderRowInlineIconBtn(
        box_sz, is_copied ? DshIcon::CheckMark : DshIcon::Copy, icon_sz,
        is_copied ? copied_col : rest_col,
        is_copied ? copied_col : hover_col,
        [ctrl, text = std::move(text_to_copy), copied_until, feedback_sec]() mutable {
          if (ctrl) ctrl->copyToClipboard(text);
          const double until = el::animationNowMs() + feedback_sec * 1000.0;
          copied_until.set(until);
          el::postDelayed(feedback_sec + 0.05, [copied_until, until]() mutable {
            if (copied_until.valid() && copied_until.peek() == until) {
              copied_until.set(0.0);
            }
          });
        });
  });
}

void renderPathContextMenu(uint64_t key, const std::shared_ptr<AppController>& ctrl,
                           std::wstring path_w, bool is_dir, el::Slot child) {
  el::ui::Key(key, [&]() {
    std::vector<el::ui::ContextMenuItem> items;
    if (!is_dir) items.push_back({L"open", std::wstring(ctrl->tr(L"在右侧栏打开", L"Open in sidebar")), L"panel-right"});
    if (!ctrl->isActiveWorkspaceRemote()) items.push_back({L"reveal", std::wstring(ctrl->tr(L"在资源管理器中显示", L"Reveal in Explorer")), L"folder"});
    items.push_back({L"copy", std::wstring(ctrl->tr(L"复制路径", L"Copy path")), L"copy"});
    el::ui::ContextMenuProps cm;
    cm.items = &items;
    cm.minWidth = 172.f;
    cm.onCommand = [ctrl, path_w = std::move(path_w)](const std::wstring& cmd) {
      if (cmd == L"open") ctrl->openWorkspaceFileInDock(path_w);
      else if (cmd == L"reveal") ctrl->revealPathInFileManager(path_w);
      else if (cmd == L"copy") ctrl->copyTextWithToast(path_w, std::wstring(ctrl->tr(L"已复制路径", L"Path copied")));
    };
    el::ui::ContextMenu(cm, std::move(child));
  });
}

void renderUrlContextMenu(uint64_t key, const std::shared_ptr<AppController>& ctrl,
                          std::wstring url_w, el::Slot child) {
  el::ui::Key(key, [&]() {
    std::vector<el::ui::ContextMenuItem> items = {
        {L"open", std::wstring(ctrl->tr(L"在浏览器中打开", L"Open in browser")), L"external-link"},
        {L"copy", std::wstring(ctrl->tr(L"复制链接", L"Copy URL")), L"copy"},
    };
    el::ui::ContextMenuProps cm;
    cm.items = &items;
    cm.minWidth = 156.f;
    cm.onCommand = [ctrl, url_w = std::move(url_w)](const std::wstring& cmd) {
      if (cmd == L"open") ctrl->openChatLink(url_w);
      else if (cmd == L"copy") ctrl->copyTextWithToast(url_w, std::wstring(ctrl->tr(L"已复制链接", L"URL copied")));
    };
    el::ui::ContextMenu(cm, std::move(child));
  });
}

}  // namespace dsh::ui
