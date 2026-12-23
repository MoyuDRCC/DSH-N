#include "ui/views/shell/shell_views.h"

#include "el/core/animation.h"
#include "el/gfx/image.h"
#include "el/gfx/svg_doc.h"
#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/dsh_theme.h"
#include "ui/theme/motion_primitives.h"
#include "ui/theme/shortcut_catalog.h"
#include "ui/widgets/open_in_app.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace dsh::ui {

namespace {

constexpr float kZoomMin = 0.25f;
constexpr float kZoomMax = 4.0f;
constexpr float kZoomStep = 0.25f;
constexpr std::array<float, 5> kZoomPresets = {0.25f, 0.5f, 1.0f, 1.5f, 2.0f};

std::wstring formatByteSize(uint64_t bytes) {
  if (bytes >= 1024ull * 1024ull) {
    if (bytes % (1024ull * 1024ull) == 0) {
      return std::to_wstring(bytes / (1024ull * 1024ull)) + L" MB";
    }
    const uint64_t tenths = (bytes * 10ull + 512ull * 1024ull) / (1024ull * 1024ull);
    return std::to_wstring(tenths / 10ull) + L"." + std::to_wstring(tenths % 10ull) + L" MB";
  }
  return std::to_wstring((bytes + 512ull) / 1024ull) + L" KB";
}

// 对齐原版 document-zoom.ts steppedZoom：从当前实际缩放倍率吸附到下一个 25% 刻度
float steppedZoom(float current, int direction) noexcept {
  constexpr float kEps = 1e-4f;
  const float scaled = current / kZoomStep;
  const float target = (direction > 0)
                           ? (std::floor(scaled + kEps) + 1.f) * kZoomStep
                           : (std::ceil(scaled - kEps) - 1.f) * kZoomStep;
  return std::clamp(std::round(target * 100.f) / 100.f, kZoomMin, kZoomMax);
}

el::EventFn onFileLeftDown(std::function<void()> fn) {
  return [f = std::move(fn)](el::Event& ev) {
    if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
    if (f) f();
    ev.stop();
    return true;
  };
}

void renderFileText(std::wstring_view text,
                    float size,
                    el::TokenId color_tok,
                    int weight = 400,
                    el::Modifier mod = {},
                    bool single_line = true,
                    el::TokenId font_tok = el::Tk::kFontBase,
                    el::Align align = el::Align::Start) {
  el::FontSpec fs = el::Tok::font(font_tok);
  fs.size = size;
  fs.weight = weight;
  el::ui::TextProps tp{text, font_tok, color_tok};
  tp.fontSpec = &fs;
  tp.align = align;
  if (single_line) {
    tp.maxLines = 1;
    tp.ellipsis = true;
    tp.wrap = false;
  } else {
    tp.wrap = true;
  }
  el::ui::Text(tp, std::move(mod));
}

// 绘制 0.5px 发丝水平分隔线（对齐原版 border-bottom: 0.5px solid var(--dsw-alias-border-l3)）
void renderHairlineH(el::Color col) {
  el::ui::PaintBoxProps pb;
  pb.paint = [col](el::Canvas& cv, const el::Rect& r) {
    const float y = r.y + r.h * 0.5f;
    cv.drawLine({r.x, y}, {r.right(), y}, col, 0.5f);
  };
  el::ui::PaintBox(pb, el::Mod().fillMaxWidth().fixedHeight(1.f));
}

// 严格对齐原版 failure-line.ts 与 locales.ts 的失败文案映射（动态格式化上限字节并处理空详情）
std::wstring fileFailureMessage(const AppController& ctrl,
                                FileLoadFailureKind kind,
                                std::wstring_view detail,
                                uint64_t limit_bytes = 0) {
  switch (kind) {
    case FileLoadFailureKind::NotFound:
      return std::wstring(ctrl.tr(L"文件不存在，可能已被移动或删除",
                                  L"File not found. It may have been moved or deleted."));
    case FileLoadFailureKind::NotRegularFile:
      return std::wstring(ctrl.tr(L"该路径不是普通文件，没有可显示的内容",
                                  L"Not a regular file, nothing to display."));
    case FileLoadFailureKind::NotText:
      return std::wstring(ctrl.tr(L"该格式文件暂时无法预览",
                                  L"Preview is not available for this file type yet."));
    case FileLoadFailureKind::TooLarge: {
      const std::wstring limit_str = formatByteSize(limit_bytes > 0 ? limit_bytes : 512ull * 1024ull);
      return ctrl.isEnglish()
                 ? (L"This page exceeds the " + limit_str + L" limit and cannot be read.")
                 : (L"单页内容超过 " + limit_str + L" 上限，无法读取");
    }
    case FileLoadFailureKind::Unavailable:
    default: {
      if (detail.empty()) {
        return std::wstring(ctrl.tr(L"读取失败", L"Read failed"));
      }
      return std::wstring(ctrl.tr(L"读取失败：", L"Read failed: ")) + std::wstring(detail);
    }
  }
}

enum class EmptyRecourse : uint8_t {
  None = 0,
  Open = 1,
  Retry = 2,
};

// 对齐原版 emptyFailureRecourse：not-found / not-regular-file 无按钮，not-text / too-large 提供系统打开，其余提供重试
EmptyRecourse emptyFailureRecourseFor(FileLoadFailureKind kind) noexcept {
  switch (kind) {
    case FileLoadFailureKind::NotText:
    case FileLoadFailureKind::TooLarge:
      return EmptyRecourse::Open;
    case FileLoadFailureKind::NotFound:
    case FileLoadFailureKind::NotRegularFile:
      return EmptyRecourse::None;
    case FileLoadFailureKind::Unavailable:
    default:
      return EmptyRecourse::Retry;
  }
}

// 对齐原版 LoadingIndicator.tsx：延迟 100ms 再显现 28px 旋转呼吸环 + 「文档渲染中...」，消除小文件瞬间闪烁
void renderFileLoadingState(const AppController& ctrl, const OpenFileTab& ft, const DshPalette& pal) {
  constexpr double kSpinnerDelayMs = 100.0;
  auto armed_ts = el::ui::UseMemo<std::shared_ptr<double>>(0x10ADu, [] {
    return std::make_shared<double>(-1.0);
  });
  const double elapsed_ms =
      (ft.loading_started_ms > 0.0) ? std::max(0.0, el::animationNowMs() - ft.loading_started_ms) : kSpinnerDelayMs;
  if (elapsed_ms < kSpinnerDelayMs) {
    if (*armed_ts != ft.loading_started_ms) {
      *armed_ts = ft.loading_started_ms;
      const double wait_sec = std::max(0.01, (kSpinnerDelayMs - elapsed_ms) / 1000.0);
      el::postDelayed(wait_sec, []() { el::requestCompose(); });
    }
    el::ui::Box(el::Mod().fillMaxSize());
    return;
  }
  el::ui::Column(
      el::Mod()
          .fillMaxSize()
          .padding(24.f)
          .gapSize(12.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center),
      [&]() {
        renderStateDot(SessionDotState::Ongoing, pal.text_tertiary, 28.f);
        renderFileText(ctrl.tr(L"文档渲染中...", L"Rendering document..."),
                       14.f, el::Tk::kColorTextSecondary, 400, {}, false, el::Tk::kFontBase, el::Align::Center);
      });
}

// 对齐原版 TextPreview.module.css .empty：居中无外框画布、36px 灰化 0.6 不透明度图标 + 13px 文案 + 按类型区分的突出操作控件
void renderFileEmptyState(const std::shared_ptr<AppController>& ctrl,
                          const OpenFileTab& ft,
                          const std::wstring& content_id,
                          const DshPalette& pal,
                          std::wstring_view message,
                          EmptyRecourse recourse) {
  el::ui::Column(
      el::Mod()
          .fillMaxSize()
          .padding(24.f, 0.f)
          .gapSize(16.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center),
      [&]() {
        renderFileTypeBadge(ft.path, 36.f, /*muted=*/true);
        renderFileText(message, 13.f, el::Tk::kColorTextSecondary, 400,
                       el::Mod().maxSize(420.f, 120.f), false, el::Tk::kFontBase, el::Align::Center);
        if (recourse == EmptyRecourse::Open && !ft.is_remote) {
          // 对齐原版 OpenPathEmptyAction：空态下采用 36px 突出态带文字标签的分体按钮
          renderOpenFileTargetButton(ctrl, pal, ft.path, /*prominent=*/true);
        } else if (recourse == EmptyRecourse::Retry) {
          renderDockRetryCapsuleBtn(pal, ctrl->tr(L"重试", L"Retry"),
                                    [ctrl, content_id]() { ctrl->reloadOpenFileInDock(content_id); });
        }
      });
}

// 对齐原版 TextPreview.module.css .changed + .action：位于路径栏上方，按钮紧随提示文案右侧 10px（r=8px）
void renderTopNoticeBanner(const DshPalette& pal,
                           bool is_dark,
                           std::wstring_view text,
                           std::wstring_view action_label,
                           std::function<void()> on_action) {
  const el::Color action_hover = is_dark ? el::Color(0xFF353638u) : pal.bg_hover;
  el::ui::Row(
      el::Mod()
          .fillMaxWidth()
          .padding(10.f, 6.f)
          .gapSize(10.f)
          .background(pal.bg_elevated)
          .alignItems(el::Align::Center),
      [&]() {
        renderFileText(text, 12.f, el::Tk::kColorTextSecondary, 400, {}, true);
        renderHoverSurface(
            el::LayoutKind::Row,
            el::Mod()
                .padding(10.f, 4.f)
                .alignItems(el::Align::Center)
                .justifyContent(el::Justify::Center)
                .cursorShape(el::CursorShape::Hand),
            pal.bg_elevated, action_hover, 8.f, pal.border_hairline, 0.5f,
            onFileLeftDown(std::move(on_action)),
            [&]() { renderFileText(action_label, 13.f, el::Tk::kColorTextPrimary, 400); });
      });
  renderHairlineH(pal.border_l1);
}

// 图片预览视图（对齐原版 ImageBody + ZoomViewport + ZoomControls）：
// - 无灰底黑边：通过绘制期尺寸观察器实时跟踪视口尺寸，按图像真实宽高与适应宽度/缩放倍率精确计算绘制尺寸，12px 圆角直接裁在图像本身
// - 双轴滚动视口：小于视口时居中显示，放大或长图时支持自然滚动，仅 Ctrl+滚轮缩放
// - 底部 72px 悬停揭示 + 420ms 单调票据延迟退场 + 独立 140ms(透明)/180ms(位移缩放)入场与 160ms 退场动效
void renderImagePreviewBody(const std::shared_ptr<AppController>& ctrl,
                            const OpenFileTab& ft,
                            const DshPalette& pal) {
  const std::wstring img_src = ft.local_preview_path.empty() ? ft.path : ft.local_preview_path;
  struct ImageZoomState {
    std::wstring src;
    uint64_t reload_rev = 0;
    bool svg_probed = false;
    float svg_w = 0.f;
    float svg_h = 0.f;
    bool fit_width = true;
    float zoom = 1.0f;
    bool in_reveal_zone = false;
    bool controls_hovered = false;
    bool menu_open = false;
    bool controls_visible = false;
    uint64_t hide_ticket = 0;
    // 独立入退场进度（opacity 140ms / transform 180ms 入场，160ms 退场）
    float op_t = 0.f;
    float op_from = 0.f;
    float xform_t = 0.f;
    float xform_from = 0.f;
    float anim_target = 0.f;
    double anim_start_ms = 0.0;
    bool anim_active = false;
    bool anim_tick_armed = false;
  };
  auto st_holder = el::ui::UseState(std::make_shared<ImageZoomState>());
  auto vp_size_state = el::ui::UseState(el::Size{0.f, 0.f});
  auto st = st_holder.peek();
  if (st->src != img_src) {
    *st = ImageZoomState{img_src, ft.reload_rev};
  } else if (st->reload_rev != ft.reload_rev) {
    // 磁盘图片被修改/重建或手动重载时，主动失效后端位图缓存并重新探测 SVG 尺寸
    st->reload_rev = ft.reload_rev;
    st->svg_probed = false;
    st->svg_w = 0.f;
    st->svg_h = 0.f;
    if (auto* store = el::imagesOrNull()) {
      store->invalidate(img_src);
    }
  }

  // 绘制期尺寸观测值（布局完成后自动回填并触发重组，避免窗口/分栏缩放后残留旧宽度导致横向滚动条）
  const el::Size observed_vp = vp_size_state.get();
  const float vp_w = (observed_vp.w > 16.f) ? observed_vp.w : 560.f;
  const float vp_h = (observed_vp.h > 16.f) ? observed_vp.h : 520.f;

  // 查询图像固有尺寸（光栅图经 ImageStore，SVG 经 SvgDocument 缓存解析）并按原版公式计算 fitWidthZoom
  float img_w = 0.f;
  float img_h = 0.f;
  const bool is_svg = (img_src.size() >= 4 &&
                       std::wstring_view(img_src).ends_with(L".svg")) ||
                      (img_src.size() >= 4 &&
                       std::wstring_view(img_src).ends_with(L".SVG"));
  if (is_svg) {
    if (!st->svg_probed) {
      st->svg_probed = true;
      el::SvgDocument doc;
      if (el::SvgDocument::loadFile(img_src, &doc) && doc.valid()) {
        st->svg_w = doc.width;
        st->svg_h = doc.height;
      }
    }
    img_w = st->svg_w;
    img_h = st->svg_h;
  } else if (auto* store = el::imagesOrNull()) {
    const el::ImageInfo info = store->info(img_src);
    if (info.ready && info.width > 0.f && info.height > 0.f) {
      img_w = info.width;
      img_h = info.height;
    }
  }
  const float fit_zoom =
      (img_w > 0.f) ? std::min(1.f, std::max(1.f, vp_w - 24.f) / img_w) : 1.0f;
  const float effective_zoom =
      st->fit_width ? fit_zoom : std::clamp(st->zoom, kZoomMin, kZoomMax);

  const auto set_controls_visible = [](ImageZoomState& s, bool vis) {
    if (s.controls_visible == vis) return;
    s.controls_visible = vis;
    if (el::isReducedMotion()) {
      s.op_t = s.op_from = s.xform_t = s.xform_from = s.anim_target = vis ? 1.f : 0.f;
      s.anim_active = false;
    } else {
      s.op_from = s.op_t;
      s.xform_from = s.xform_t;
      s.anim_target = vis ? 1.f : 0.f;
      s.anim_start_ms = el::animationNowMs();
      s.anim_active = true;
    }
    el::requestCompose();
  };

  // 使用单调递增票据防抖，仅弱持有 ImageZoomState，连续缩放或快速进出热区时不会滞留也不延长对象生命周期
  const auto schedule_hide = [st, set_controls_visible]() {
    if (st->in_reveal_zone || st->controls_hovered || st->menu_open) return;
    const uint64_t ticket = ++st->hide_ticket;
    std::weak_ptr<ImageZoomState> weak_st = st;
    el::postDelayed(0.42, [weak_st, ticket, set_controls_visible]() {
      auto s = weak_st.lock();
      if (!s || s->hide_ticket != ticket) return;
      if (s->in_reveal_zone || s->controls_hovered || s->menu_open) return;
      set_controls_visible(*s, false);
    });
  };

  const auto show_controls_briefly = [st, set_controls_visible, schedule_hide]() {
    ++st->hide_ticket;
    set_controls_visible(*st, true);
    schedule_hide();
  };

  const auto apply_fixed_zoom = [st, show_controls_briefly](float next) {
    st->fit_width = false;
    st->zoom = std::clamp(next, kZoomMin, kZoomMax);
    show_controls_briefly();
    el::requestCompose();
  };

  const auto apply_fit_width = [st, show_controls_briefly]() {
    st->fit_width = true;
    st->zoom = 1.0f;
    show_controls_briefly();
    el::requestCompose();
  };

  // 推进 ZoomControls 双曲线入退场进度（对齐 ZoomControls.module.css：入场 140ms ease-out / 180ms spring-out，退场 160ms ease-in）
  if (st->anim_active) {
    const double now = el::animationNowMs();
    const bool entering = (st->anim_target > 0.5f);
    const double op_dur = entering ? 140.0 : 160.0;
    const double xf_dur = entering ? 180.0 : 160.0;
    const float op_raw = static_cast<float>(std::clamp((now - st->anim_start_ms) / op_dur, 0.0, 1.0));
    const float xf_raw = static_cast<float>(std::clamp((now - st->anim_start_ms) / xf_dur, 0.0, 1.0));
    const el::CubicBezier enter_xf{0.22f, 1.f, 0.36f, 1.f};
    const float op_eased = entering ? el::ease(el::Easing::EaseOut, op_raw) : el::ease(el::Easing::EaseIn, op_raw);
    const float xf_eased = entering ? enter_xf.eval(xf_raw) : el::ease(el::Easing::EaseIn, xf_raw);
    st->op_t = st->op_from + (st->anim_target - st->op_from) * op_eased;
    st->xform_t = st->xform_from + (st->anim_target - st->xform_from) * xf_eased;
    if (op_raw >= 1.0f && xf_raw >= 1.0f) {
      st->op_t = st->xform_t = st->anim_target;
      st->anim_active = false;
    } else if (!st->anim_tick_armed) {
      st->anim_tick_armed = true;
      std::weak_ptr<ImageZoomState> weak_st = st;
      el::postDelayed(0.0, [weak_st]() {
        if (auto s = weak_st.lock()) {
          s->anim_tick_armed = false;
          if (s->anim_active) el::requestCompose();
        }
      });
    }
  }

  const float op_v = std::clamp(st->op_t, 0.f, 1.f);
  const float xf_v = std::clamp(st->xform_t, 0.f, 1.f);

  struct ViewportSizeObserver : el::VisualBase {
    el::State<el::Size> vpSize;
  };
  auto vp_vis = std::make_shared<ViewportSizeObserver>();
  vp_vis->vpSize = vp_size_state;

  el::EmitSpec frame_spec;
  frame_spec.kind = el::ComponentKind::Box;
  frame_spec.layout = el::LayoutKind::Stack;
  frame_spec.hitTestable = true;
  frame_spec.visual = vp_vis;
  frame_spec.draw = [](const void* vp, el::Canvas&) {
    const auto& v = *static_cast<const ViewportSizeObserver*>(vp);
    if (!v.vpSize.valid() || v.bounds.w < 16.f || v.bounds.h < 16.f) return;
    const el::Size prev = v.vpSize.peek();
    if (std::fabs(v.bounds.w - prev.w) > 0.5f || std::fabs(v.bounds.h - prev.h) > 0.5f) {
      v.vpSize.set(el::Size{v.bounds.w, v.bounds.h});
    }
  };
  frame_spec.onEvent = [st, effective_zoom, apply_fixed_zoom, set_controls_visible, schedule_hide](el::Event& ev) -> bool {
    if (ev.type == el::EventType::PointerMove) {
      if (ev.bounds.h > 8.f) {
        const bool in_zone = (ev.pos.y >= ev.bounds.h - 72.f && ev.pos.y <= ev.bounds.h + 2.f &&
                              ev.pos.x >= 0.f && ev.pos.x <= ev.bounds.w);
        if (in_zone != st->in_reveal_zone) {
          st->in_reveal_zone = in_zone;
          if (in_zone) {
            ++st->hide_ticket;
            set_controls_visible(*st, true);
          } else {
            schedule_hide();
          }
        }
      }
      return false;
    }
    if (ev.type == el::EventType::PointerLeave) {
      if (st->in_reveal_zone) {
        st->in_reveal_zone = false;
        schedule_hide();
      }
      return false;
    }
    // 对齐原版 ZoomViewport：仅 Ctrl+滚轮缩放，普通滚轮交由双轴 Scroll 自然滚动大图
    if (ev.type == el::EventType::Wheel && ev.ctrl && ev.wheel != 0.f) {
      apply_fixed_zoom(steppedZoom(effective_zoom, ev.wheel > 0.f ? 1 : -1));
      ev.stop();
      return true;
    }
    return false;
  };

  el::Emit(
      frame_spec,
      el::Mod().fillMaxSize().clipContent(),
      [&]() {
        // 1. 双轴滚动居中画布（浮层滚动条不占布局槽位、透明背景零灰框、12px 边距、适应宽度严格零滚动条、图片自身 12px 圆角裁切）
        el::ui::ScrollProps sp;
        sp.bothAxes = true;
        sp.showBar = true;
        sp.gutter = el::ScrollbarGutter::Overlay;
        el::ui::Scroll(sp, el::Mod().fillMaxSize(), [&]() {
          const float max_fit_w = std::max(1.f, std::floor(vp_w - 24.f));
          float draw_w = (img_w > 0.f) ? std::max(1.f, std::floor(img_w * effective_zoom))
                                       : std::max(64.f, max_fit_w);
          float draw_h = (img_h > 0.f) ? std::max(1.f, std::floor(img_h * effective_zoom))
                                       : std::max(64.f, std::floor(vp_h - 24.f));
          if (st->fit_width && img_w > 0.f && draw_w > max_fit_w) {
            draw_w = max_fit_w;
            draw_h = std::max(1.f, std::floor(img_h * (draw_w / img_w)));
          }
          const float stage_h = std::max(std::floor(vp_h), draw_h + 24.f);
          el::ui::Column(
              el::Mod()
                  .minSize(0.f, stage_h)
                  .padding(12.f)
                  .alignItems(el::Align::Center)
                  .justifyContent(el::Justify::Center),
              [&]() {
                el::ui::Key(ft.reload_rev, [&]() {
                  el::ui::ImageProps ip;
                  ip.src = img_src;
                  ip.fit = (img_w > 0.f && img_h > 0.f) ? el::ui::ImageFit::Fill : el::ui::ImageFit::Contain;
                  ip.onLoad = []() { el::requestCompose(); };
                  el::ui::Image(ip, el::Mod()
                                        .fixedWidth(draw_w)
                                        .fixedHeight(draw_h)
                                        .radius(12.f)
                                        .background(el::Color(0u))
                                        .clipContent());
                });
              });
        });

        // 2. 底部居中悬浮 ZoomControls（Column 布局确保 alignItems(Center) + justifyContent(End) 精准贴底 14px 居中）
        if (op_v > 0.005f || xf_v > 0.005f) {
          auto zoom_items = std::make_shared<std::vector<el::ui::DropdownItem>>();
          const std::wstring fit_lbl = std::wstring(ctrl->tr(L"适应宽度", L"Fit width"));
          zoom_items->push_back({L"fit", st->fit_width ? (fit_lbl + L"  ✓") : fit_lbl});
          for (size_t i = 0; i < kZoomPresets.size(); ++i) {
            const int pct = static_cast<int>(kZoomPresets[i] * 100.f + 0.5f);
            const bool selected = (!st->fit_width && std::fabs(effective_zoom - kZoomPresets[i]) < 0.01f);
            const std::wstring lbl = std::to_wstring(pct) + L"%";
            zoom_items->push_back({L"z:" + std::to_wstring(pct), selected ? (lbl + L"  ✓") : lbl, {}, i == 0});
          }

          const float slide_y = 16.f * (1.f - xf_v);
          const float scale_v = 0.98f + 0.02f * xf_v;

          el::EmitSpec overlay_spec;
          overlay_spec.kind = el::ComponentKind::Box;
          overlay_spec.layout = el::LayoutKind::Column;
          overlay_spec.hitTestable = false;
          el::Emit(
              overlay_spec,
              el::Mod()
                  .fillMaxSize()
                  .padding(0.f, 0.f, 0.f, 14.f)
                  .alignItems(el::Align::Center)
                  .justifyContent(el::Justify::End),
              [&]() {
                struct ZoomPanelVisual : el::VisualBase {
                  el::Color bg;
                  el::Color border;
                  el::Color shadow_far;
                  el::Color shadow_near;
                };
                auto pvis = std::make_shared<ZoomPanelVisual>();
                pvis->bg = pal.bg_surface;
                pvis->border = pal.border_card;
                pvis->shadow_far = ctrl->isDarkTheme() ? el::Color(0x60000000u) : el::Color(0x1A000000u);
                pvis->shadow_near = ctrl->isDarkTheme() ? el::Color(0x35000000u) : el::Color(0x09000000u);

                el::EmitSpec panel_spec;
                panel_spec.kind = el::ComponentKind::Box;
                panel_spec.layout = el::LayoutKind::Row;
                panel_spec.visual = pvis;
                panel_spec.hitTestable = true;
                panel_spec.draw = [](const void* vp, el::Canvas& cv) {
                  const auto& v = *static_cast<const ZoomPanelVisual*>(vp);
                  // 对齐 ZoomControls.module.css 双层阴影（0 8px 24px + 0 2px 5px）
                  cv.drawShadow(v.bounds, 16.f, 24.f, 0.f, 8.f, v.shadow_far);
                  cv.drawShadow(v.bounds, 16.f, 5.f, 0.f, 2.f, v.shadow_near);
                  cv.fillRoundRect(v.bounds, 16.f, v.bg);
                  cv.strokeRoundRect(v.bounds, 16.f, v.border, 0.5f);
                };
                panel_spec.onEvent = [st, set_controls_visible, schedule_hide](el::Event& ev) -> bool {
                  if (ev.type == el::EventType::PointerEnter) {
                    st->controls_hovered = true;
                    ++st->hide_ticket;
                    set_controls_visible(*st, true);
                  } else if (ev.type == el::EventType::PointerLeave) {
                    st->controls_hovered = false;
                    schedule_hide();
                  }
                  return false;
                };

                el::Emit(
                    panel_spec,
                    el::Mod()
                        .padding(6.f, 4.f)
                        .gapSize(2.f)
                        .alignItems(el::Align::Center)
                        .opacity(op_v)
                        .translate(0.f, slide_y)
                        .scale(scale_v, scale_v)
                        .transformOrigin(0.5f, 1.f),
                    [&]() {
                      const bool can_out = (effective_zoom > kZoomMin + 0.001f);
                      const bool can_in = (effective_zoom < kZoomMax - 0.001f);
                      renderDockToolbarIconBtn(
                          ctrl->tr(L"缩小", L"Zoom out"), !can_out, false,
                          [&]() { renderDshIcon(DshIcon::MinusThin, 14.f, can_out ? pal.text_primary : pal.text_muted); },
                          [effective_zoom, apply_fixed_zoom]() { apply_fixed_zoom(steppedZoom(effective_zoom, -1)); },
                          {}, el::Placement::AboveCenter);

                      el::ui::DropdownProps zdp;
                      zdp.items = zoom_items.get();
                      zdp.placement = el::Placement::AboveStart;
                      zdp.dense = true;
                      zdp.minWidth = 112.f;
                      zdp.onVisibleChange = [st, set_controls_visible, schedule_hide](bool open) {
                        st->menu_open = open;
                        if (open) {
                          ++st->hide_ticket;
                          set_controls_visible(*st, true);
                        } else {
                          schedule_hide();
                        }
                      };
                      zdp.onCommand = [apply_fit_width, apply_fixed_zoom, zoom_items](std::wstring cmd) {
                        if (cmd == L"fit") {
                          apply_fit_width();
                        } else if (cmd.starts_with(L"z:")) {
                          const int pct = std::stoi(cmd.substr(2));
                          apply_fixed_zoom(static_cast<float>(pct) / 100.f);
                        }
                      };
                      el::ui::Dropdown(zdp, [&]() {
                        renderHoverSurface(
                            el::LayoutKind::Row,
                            el::Mod()
                                .minSize(58.f, 28.f)
                                .padding(6.f, 0.f)
                                .gapSize(2.f)
                                .alignItems(el::Align::Center)
                                .justifyContent(el::Justify::Center)
                                .cursorShape(el::CursorShape::Hand),
                            el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f, {},
                            [&]() {
                              const std::wstring pct =
                                  std::to_wstring(static_cast<int>(std::lround(effective_zoom * 100.f))) + L"%";
                              el::FontSpec pfs = el::Tok::font(el::Tk::kFontBase);
                              pfs.size = 12.f;
                              pfs.weight = 400;
                              pfs.tabularNums = true;
                              el::ui::TextProps ptp{pct, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                              ptp.fontSpec = &pfs;
                              ptp.maxLines = 1;
                              ptp.wrap = false;
                              el::ui::Text(ptp);
                              renderDshIcon(DshIcon::ChevronDown, 12.f, pal.text_secondary);
                            });
                      });

                      renderDockToolbarIconBtn(
                          ctrl->tr(L"放大", L"Zoom in"), !can_in, false,
                          [&]() { renderDshIcon(DshIcon::PlusThin, 14.f, can_in ? pal.text_primary : pal.text_muted); },
                          [effective_zoom, apply_fixed_zoom]() { apply_fixed_zoom(steppedZoom(effective_zoom, 1)); },
                          {}, el::Placement::AboveCenter);
                    });
              });
        }
      });
}

}  // namespace

void renderDockRetryCapsuleBtn(const DshPalette& pal,
                               std::wstring_view label,
                               std::function<void()> on_click) {
  // 对齐原版 TextPreview.module.css .retry：高 32px、圆角 12px、padding 0 14px 0 12px、0.5px 边框、14px 刷新图标 + 文字
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod()
          .fixedHeight(32.f)
          .padding(12.f, 0.f, 14.f, 0.f)
          .gapSize(6.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center)
          .cursorShape(el::CursorShape::Hand),
      el::Color(0u), pal.bg_hover, 12.f, pal.border_hairline, 0.5f,
      onFileLeftDown(std::move(on_click)),
      [&]() {
        renderDshIcon(DshIcon::Refresh, 14.f, pal.text_primary);
        renderFileText(label, 13.f, el::Tk::kColorTextPrimary, 400);
      });
}

// 右侧文件预览/编辑页（严格对齐原版 PreviewFrame + TextPreview：顶层横幅 -> 38px 路径栏 -> 内容区 + 三模式 FileNavigator）
void renderDockFileTab(const std::shared_ptr<AppController>& ctrl,
                       const DshPalette& pal,
                       const el::dock::DockTab& tab,
                       bool active,
                       el::dock::PaneId owner_pane,
                       bool is_floating) {
  const OpenFileTab* ft = ctrl->findOpenFile(tab.contentId);
  if (!ft) return;

  const bool is_loading = ft->loading && !ft->has_content;
  const bool has_load_failure = (!ft->has_content && ft->load_failure != FileLoadFailureKind::None);
  const bool is_unsupported_bin = (!has_load_failure && ft->preview_kind == FilePreviewKind::UnsupportedBinary);
  const bool file_missing_or_irregular =
      ft->load_failure == FileLoadFailureKind::NotFound ||
      ft->load_failure == FileLoadFailureKind::NotRegularFile ||
      ft->meta_failure == FileLoadFailureKind::NotFound ||
      ft->meta_failure == FileLoadFailureKind::NotRegularFile;

  const bool is_html_preview = (!is_loading && !has_load_failure && ft->preview_kind == FilePreviewKind::Html && ft->preview_mode);
  const bool is_md_preview = (!is_loading && !has_load_failure && ft->preview_kind == FilePreviewKind::Markdown && ft->preview_mode);
  const bool is_img_preview = (!is_loading && !has_load_failure && ft->preview_kind == FilePreviewKind::Image && ft->preview_mode);
  const bool is_office_preview =
      (!is_loading && !has_load_failure &&
       (ft->preview_kind == FilePreviewKind::Pdf ||
        ft->preview_kind == FilePreviewKind::OfficePdf ||
        ft->preview_kind == FilePreviewKind::WordDoc ||
        ft->preview_kind == FilePreviewKind::Presentation ||
        ft->preview_kind == FilePreviewKind::Spreadsheet) &&
       ft->preview_mode);
  const bool is_source_editor =
      (!is_loading && !has_load_failure && !is_unsupported_bin &&
       !is_html_preview && !is_md_preview && !is_img_preview && !is_office_preview);

  const bool nav_open = ctrl->paneNavigatorOpen(owner_pane);
  const std::wstring reload_sc = formatShortcutDisplay(ctrl->config(), "dock.refreshActiveTab");

  el::ui::Column(el::Mod().fillMaxSize().background(pal.bg_canvas), [&]() {
    // 1. 顶部横幅（对齐原版 PreviewFrame：位于 38px 路径栏上方；元数据失败优先级高于内容变更）
    if (ft->meta_failure != FileLoadFailureKind::None && ft->has_content) {
      renderTopNoticeBanner(
          pal, ctrl->isDarkTheme(),
          fileFailureMessage(*ctrl, ft->meta_failure, ft->meta_failure_msg),
          ctrl->tr(L"重新载入", L"Reload"),
          [ctrl, cid = tab.contentId]() { ctrl->reloadOpenFileInDock(cid); });
    } else if (ft->externally_modified && ft->has_content) {
      renderTopNoticeBanner(
          pal, ctrl->isDarkTheme(),
          ctrl->tr(L"文件已更新，当前显示为旧内容", L"The file has changed, showing the previous content."),
          ctrl->tr(L"重新载入", L"Reload"),
          [ctrl, cid = tab.contentId]() { ctrl->reloadOpenFileInDock(cid); });
    }

    // 2. 精确 38px 统一路径工具栏（37px 行 + 1px 底边 0.5px border-l3，与对话顶栏严格齐平）
    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .fixedHeight(37.f)
            .padding(16.f, 0.f, 6.f, 0.f)
            .gapSize(4.f)
            .alignItems(el::Align::Center),
        [&]() {
          renderDockPathLabel(ctrl, pal, ft->path, ft->dirty, false);
          // 文档页签主体、文档动作与文件操作插件槽位
          ctrl->uiPluginHost().renderSeat(pal, "sidebar.right.tab.document,sidebar.right.tab.document.action,sidebar.right.tab.document.actions", 28.f);

          // 非不可预览二进制状态展示查看器切换、保存、换行、查找与重新读取文件工具
          if (!is_unsupported_bin) {
            const bool can_toggle_mode =
                ft->has_content &&
                (ft->preview_kind == FilePreviewKind::Html ||
                 ft->preview_kind == FilePreviewKind::Markdown ||
                 (ft->preview_kind == FilePreviewKind::Spreadsheet && !ft->binary_spreadsheet));
            if (can_toggle_mode) {
              const std::wstring preview_lbl =
                  (ft->preview_kind == FilePreviewKind::Html)
                      ? std::wstring(ctrl->tr(L"HTML 预览", L"HTML"))
                      : (ft->preview_kind == FilePreviewKind::Spreadsheet
                             ? std::wstring(ctrl->tr(L"表格视图", L"Table"))
                             : std::wstring(ctrl->tr(L"Markdown 预览", L"Markdown")));
              const std::wstring code_lbl = std::wstring(ctrl->tr(L"源码", L"Source"));
              const std::wstring cur_lbl = ft->preview_mode ? preview_lbl : code_lbl;

              auto viewer_items = std::make_shared<std::vector<el::ui::DropdownItem>>();
              viewer_items->push_back({L"preview", ft->preview_mode ? (preview_lbl + L"  ✓") : preview_lbl});
              viewer_items->push_back({L"code", !ft->preview_mode ? (code_lbl + L"  ✓") : code_lbl});

              el::ui::DropdownProps vdp;
              vdp.items = viewer_items.get();
              vdp.placement = el::Placement::BelowEnd;
              vdp.dense = true;
              vdp.onCommand = [ctrl, cid = tab.contentId, viewer_items](std::wstring cmd) {
                ctrl->setOpenFilePreviewMode(cid, cmd == L"preview");
              };
              el::ui::Dropdown(vdp, [&]() {
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod()
                        .fixedHeight(28.f)
                        .padding(6.f, 0.f)
                        .gapSize(4.f)
                        .alignItems(el::Align::Center)
                        .cursorShape(el::CursorShape::Hand),
                    el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f, {},
                    [&]() { renderFileText(cur_lbl, 12.f, el::Tk::kColorTextSecondary, 400); });
              });
            }

            if (!ft->isReadOnly() && ft->dirty) {
              el::ui::ButtonProps sb;
              sb.label = ctrl->tr(L"保存", L"Save");
              sb.type = el::ui::ButtonType::Primary;
              sb.size = el::ControlSize::Sm;
              sb.onClick = [ctrl, cid = tab.contentId]() { ctrl->saveOpenFile(cid); };
              el::ui::Button(sb);
            }

            if (is_source_editor) {
              // 对齐原版 TextPreview：切换自动换行/取消换行时直接切换图标（不常驻按压底色）
              renderDockToolbarIconBtn(
                  ft->word_wrap ? ctrl->tr(L"取消换行", L"Turn off line wrap")
                                : ctrl->tr(L"自动换行", L"Turn on line wrap"),
                  false, false,
                  [&]() {
                    renderDshIcon(ft->word_wrap ? DshIcon::NowrapLines : DshIcon::WrapLines,
                                  15.f, pal.text_secondary);
                  },
                  [ctrl, cid = tab.contentId]() { ctrl->toggleOpenFileWordWrap(cid); });

              const std::wstring find_sc = formatShortcutDisplay(ctrl->config(), "dock.findInFile");
              renderDockToolbarIconBtn(
                  ctrl->tr(L"在文件中查找", L"Find in file"), ft->controller == nullptr, false,
                  [&]() {
                    renderDshIcon(DshIcon::Search, 15.f,
                                  ft->controller == nullptr ? pal.text_muted : pal.text_secondary);
                  },
                  [ctrl, cid = tab.contentId]() {
                    if (const auto* cur = ctrl->findOpenFile(cid); cur && cur->controller) {
                      cur->controller->openSearch(false);
                    }
                  },
                  find_sc);
            }

            renderDockToolbarIconBtn(
                ctrl->tr(L"重新读取文件", L"Read the file again"), is_loading, false,
                [&]() { renderDshIcon(DshIcon::Refresh, 15.f, is_loading ? pal.text_muted : pal.text_secondary); },
                [ctrl, cid = tab.contentId]() { ctrl->reloadOpenFileInDock(cid); }, reload_sc);
          }

          // 外部系统应用打开分体按钮：仅本地文件且存在常规文件时显示（对齐原版 fileOwner 约束）
          if (!ft->is_remote && !file_missing_or_irregular) {
            el::ui::Box(el::Mod().margin(el::Edges{6.f, 0.f, 6.f, 0.f}),
                        [&]() { renderOpenFileTargetButton(ctrl, pal, ft->path); });
          }

          renderDockToolbarIconBtn(
              ctrl->tr(L"文件导航", L"File navigator"), false, nav_open,
              [&]() {
                renderDshIcon(DshIcon::FolderOpen, 16.f, nav_open ? pal.text_primary : pal.text_secondary);
              },
              [ctrl, owner_pane, nav_open]() { ctrl->setPaneNavigatorOpen(owner_pane, !nav_open); });
        });
    renderHairlineH(pal.border_card);

    // >512 KB 大文件截断只读提示条
    if (ft->truncated && ft->has_content) {
      const std::wstring size_tag =
          ft->total_bytes > 0 ? (L" (" + formatByteSize(ft->total_bytes) + L")") : std::wstring{};
      const std::wstring trunc_msg =
          ctrl->isEnglish()
              ? (L"File exceeds 512 KB" + size_tag + L" — read-only preview")
              : (L"文件超过 512 KB" + size_tag + L"，当前为只读预览");
      el::ui::Row(
          el::Mod()
              .fillMaxWidth()
              .fixedHeight(28.f)
              .padding(14.f, 0.f)
              .gapSize(6.f)
              .background(pal.warning.withAlpha(0.12f))
              .alignItems(el::Align::Center),
          [&]() {
            renderDshIcon(DshIcon::InfoCircle, 13.f, pal.warning);
            renderFileText(trunc_msg, 11.5f, el::Tk::kColorTextSecondary, 500, el::Mod().growWeight(1.f));
          });
      renderHairlineH(pal.border_l1);
    }

    // 3. 主内容区 + 三模式响应式浮动 FileNavigator（push / overlay / fill）
    renderFilePreviewWithNavigator(ctrl, pal, owner_pane, tab.id, [&]() {
      if (is_loading) {
        el::ui::Key(0xD600u, [&]() { renderFileLoadingState(*ctrl, *ft, pal); });
      } else if (has_load_failure) {
        el::ui::Key(0xD607u, [&]() {
          renderFileEmptyState(ctrl, *ft, tab.contentId, pal,
                               fileFailureMessage(*ctrl, ft->load_failure, ft->load_failure_msg,
                                                  ft->load_failure_limit_bytes),
                               emptyFailureRecourseFor(ft->load_failure));
        });
      } else if (is_unsupported_bin) {
        el::ui::Key(0xD601u, [&]() {
          renderFileEmptyState(ctrl, *ft, tab.contentId, pal,
                               ctrl->tr(L"该格式文件暂时无法预览", L"Preview is not available for this file type yet."),
                               EmptyRecourse::Open);
          // 不可预览文件的插件槽位
          ctrl->uiPluginHost().renderSeat(pal, "sidebar.right.tab.document.unpreviewable", 36.f);
        });
      } else if (is_html_preview) {
        el::ui::Key(0xD602u, [&]() {
          el::ui::NativeWebViewProps wp;
          wp.url = ft->file_url;
          wp.controller = ft->webview_ctrl;
          wp.visible = active && !shouldHideDockWebViewForModal(*ctrl, ft->webview_ctrl) &&
                       (ctrl->isDockVisibleOnCurrentPage() || is_floating);
          wp.showToolbar = false;
          wp.devTools = true;
          wp.airspaceAutoHide = true;
          wp.onNewWindowRequested = [ctrl](const std::wstring& u) { ctrl->openBrowserInDock(u); };
          el::ui::NativeWebView(wp, el::Mod().fillMaxSize());
        });
      } else if (is_md_preview) {
        el::ui::Key(0xD603u, [&]() {
          el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxSize().padding(16.f, 12.f), [&]() {
            const std::wstring base_dir = std::filesystem::path(ft->path).parent_path().wstring();
            el::ui::MarkdownProps mp;
            mp.markdown = ft->content;
            mp.fontSize = ctrl->resolvedBodyFontSize();
            mp.enableFrontmatter = true;
            mp.onLinkClick = [ctrl, base_dir](std::wstring_view url) { ctrl->openChatLink(url, base_dir); };
            el::ui::Markdown(mp, el::Mod().fillMaxWidth());
          });
        });
      } else if (is_img_preview) {
        el::ui::Key(0xD604u, [&]() { renderImagePreviewBody(ctrl, *ft, pal); });
      } else if (is_office_preview) {
        el::ui::Key(0xD605u, [&]() { renderOfficeDocumentPreview(ctrl, *ft, tab.contentId, pal); });
      } else {
        el::ui::Key(0xD606u, [&]() {
          const std::wstring code_font = ctrl->resolvedCodeFontFamilyW();
          const float code_fs = static_cast<float>(ctrl->codeFontSizePx());
          el::ui::Key(ft->reload_rev, [&]() {
            el::ui::CodeEditorProps ep;
            ep.initialValue = ft->content;
            ep.language = ft->language.c_str();
            ep.fontFamily = code_font.c_str();
            ep.fontSize = code_fs;
            ep.lineHeight = std::round(code_fs * 1.55f);
            ep.controller = ft->controller;
            ep.framed = false;
            ep.readOnly = ft->isReadOnly();
            ep.wordWrap = ft->word_wrap;
            ep.showLineNumbers = true;
            ep.showMinimap = false;
            if (!ft->isReadOnly()) {
              ep.onChange = [ctrl, cid = tab.contentId](std::wstring_view text) {
                ctrl->updateOpenFileContent(cid, std::wstring(text));
              };
              ep.onSave = [ctrl, cid = tab.contentId]() { ctrl->saveOpenFile(cid); };
            }
            el::ui::CodeEditor(ep, el::Mod().fillMaxSize());
          });
        });
      }
    });
  });
}

}  // namespace dsh::ui
