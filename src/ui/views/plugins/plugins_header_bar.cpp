#include "ui/views/plugins/plugins_header_bar.h"

#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/dsh_segmented_slider.h"
#include "ui/widgets/dsh_tooltip.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

namespace dsh::ui {

namespace {

constexpr float kNoTabsRestHeight = 96.f;
constexpr float kNoTabsCompactHeight = 64.f;
constexpr float kWithTabsRestHeight = 146.f;
constexpr float kWithTabsCompactHeight = 66.f;

// 顶栏底缘 0.5px 吸顶分割线绘制载荷（依托容器 drawOver 绘制，不占布局高度杜绝临界 1px 跳变）
struct HeaderBarVisual : el::VisualBase {
  el::Color border_col{0u};
  bool show_border = false;
};

void drawHeaderBottomBorder(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const HeaderBarVisual*>(vp);
  if (v.show_border && v.border_col.a() > 0 && v.bounds.w > 0.f && v.bounds.h > 0.f) {
    cv.fillRect({v.bounds.x, v.bounds.bottom() - 0.5f, v.bounds.w, 0.5f}, v.border_col);
  }
}

void renderHeaderText(std::wstring_view text,
                      float size,
                      float line_h,
                      int weight,
                      el::TokenId color_tok,
                      bool single_line = false) {
  el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
  f.size = size;
  f.weight = weight;
  f.lineHeight = line_h;
  el::ui::TextProps tp{text, el::Tk::kFontBase, color_tok};
  tp.fontSpec = &f;
  if (single_line) { tp.wrap = false; tp.maxLines = 1; tp.ellipsis = true; }
  el::ui::Text(tp);
}

// 透明事件穿透容器：子节点正常命中，空白区透传给 Stack 下层（防止叠放层遮挡 Tabs / 信息按钮）
void emitPassthroughLayer(el::LayoutKind layout, el::Modifier mod, el::Slot content, bool inert = false) {
  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Box;
  spec.layout = layout;
  spec.hitTestable = false;
  spec.inert = inert;
  el::Emit(spec, std::move(mod), std::move(content));
}

// 渲染顶栏 32px 操作按钮（统一承载刷新、查看安装任务与添加插件主按钮，窄屏自动切图标模式）
void renderToolbarCapsuleBtn(const DshPalette& pal,
                             std::wstring_view label,
                             bool is_primary,
                             bool compact_icon_only,
                             bool disabled,
                             float radius,
                             el::Slot icon_slot,
                             std::function<void()> on_click) {
  const el::Color rest_bg = is_primary ? pal.btn_primary_fill : el::Color(0u);
  const el::Color hover_bg = is_primary ? pal.btn_primary_hover : pal.bg_hover;
  const el::Color active_bg = is_primary ? pal.btn_primary_fill.mix(pal.btn_primary_hover, 0.65f) : pal.bg_active;
  const el::Color border_col = is_primary ? el::Color(0u) : pal.border_card;
  const float border_w = is_primary ? 0.f : 0.5f;
  const el::TokenId fg_tok = is_primary ? el::Tk::kColorBgPage : el::Tk::kColorTextPrimary;

  renderDshTooltip(
      label, el::Placement::BelowCenter,
      [&]() {
        el::Modifier m = el::Mod()
                             .fixedHeight(32.f)
                             .gapSize(6.f)
                             .opacity(disabled ? 0.55f : 1.f)
                             .alignItems(el::Align::Center)
                             .justifyContent(el::Justify::Center)
                             .cursorShape(disabled ? el::CursorShape::NotAllowed : el::CursorShape::Hand);
        if (compact_icon_only) m.fixedWidth(32.f);
        else m.padding(12.f, 0.f);
        renderHoverSurface(
            el::LayoutKind::Row, std::move(m), rest_bg, hover_bg, radius, border_col, border_w,
            disabled ? el::EventFn{} : el::ui::makeActivatableHandler(std::move(on_click)),
            [&]() {
              if (icon_slot) icon_slot();
              if (!compact_icon_only) renderHeaderText(label, 13.f, 20.f, is_primary ? 500 : 400, fg_tok, true);
            },
            active_bg, !disabled, disabled);
      },
      {}, 500, disabled || !compact_icon_only);
}

void renderHeadingIntroRow(const PluginsHeaderBarProps& props, const DshPalette& pal) {
  el::ui::Row(el::Mod().gapSize(4.f).alignItems(el::Align::Center), [&]() {
    renderHeaderText(props.intro, 13.f, 20.f, 400, el::Tk::kColorTextSecondary, true);
    if (!props.intro_tooltip.empty()) {
      DshRichTooltipOpts tip_opts;
      tip_opts.placement = el::Placement::BelowStart;
      tip_opts.delay_ms = 300;
      tip_opts.max_width = 300.f;
      tip_opts.open_on_click = true;
      renderDshRichTooltip(props.intro_tooltip, tip_opts, [&]() {
        renderHoverSurface(
            el::LayoutKind::Row,
            el::Mod().fixedWidth(20.f).fixedHeight(20.f).alignItems(el::Align::Center)
                .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
            el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f, nullptr,
            [&]() { renderDshIcon(DshIcon::InfoCircle, 12.f, pal.text_muted); }, pal.bg_active, true);
      });
    }
  });
}

void renderAddPluginToolbarAction(const std::shared_ptr<AppController>& ctrl,
                                  const PluginsHeaderBarProps& props,
                                  const DshPalette& pal,
                                  bool compact_icons_only) {
  if (props.has_active_install_task) {
    renderToolbarCapsuleBtn(
        pal, ctrl->tr(L"查看安装任务", L"View installation"), true, compact_icons_only, false, 12.f,
        [&]() { renderDshIcon(DshIcon::PlusThin, 13.f, pal.btn_primary_fg); }, props.on_open_add_modal);
    return;
  }

  el::ui::Row(
      el::Mod().fixedHeight(32.f).background(pal.btn_primary_fill).radius(12.f)
          .alignItems(el::Align::Center).clipContent(),
      [&]() {
        renderToolbarCapsuleBtn(
            pal, ctrl->tr(L"添加插件", L"Add plugin"), true, compact_icons_only, false, 0.f,
            [&]() { renderDshIcon(DshIcon::PlusThin, 13.f, pal.btn_primary_fg); }, props.on_open_add_modal);

        el::ui::Box(el::Mod().fixedWidth(0.5f).fixedHeight(16.f).background(pal.btn_primary_fg.withAlpha(0.28f)));

        std::vector<el::ui::DropdownItem> add_items = {
            {L"install_existing", std::wstring(ctrl->tr(L"安装第三方插件", L"Install a third-party plugin")), {}, false, false},
            {L"create_plugin", std::wstring(ctrl->tr(L"让 Agent 创建插件", L"Let the agent create a plugin")), {}, !props.creator_available, true},
        };
        el::ui::DropdownProps dp;
        dp.items = &add_items;
        dp.placement = el::Placement::BelowEnd;
        dp.minWidth = 320.f;
        dp.itemHeight = 72.f;
        dp.onCommand = [open_add = props.on_open_add_modal, create_fn = props.on_create_plugin](std::wstring cmd) {
          if (cmd == L"install_existing" && open_add) open_add();
          else if (cmd == L"create_plugin" && create_fn) create_fn();
        };
        dp.itemSlot = [ctrl, pal](const el::ui::DropdownItem& item) {
          const bool is_creator = (item.key == L"create_plugin");
          const std::wstring_view title = is_creator
              ? ctrl->tr(L"让 Agent 创建插件", L"Let the agent create a plugin")
              : ctrl->tr(L"安装第三方插件", L"Install a third-party plugin");
          const std::wstring_view sub = is_creator
              ? ctrl->tr(L"进入创造模式，制作属于你的 DSH 插件", L"Enter Creator mode and make your own DSH plugin")
              : ctrl->tr(L"支持扩展包目录、安装包与官方隐藏插件", L"Supports local bundles, packages, and official plugins");
          el::ui::Row(
              el::Mod().fillMaxWidth().fillMaxHeight().padding(12.f, 6.f).gapSize(10.f)
                  .alignItems(el::Align::Center).opacity(item.disabled ? 0.45f : 1.f),
              [&]() {
                renderDshIcon(is_creator ? DshIcon::Sparkle : DshIcon::DownloadTray, 15.f,
                              is_creator ? pal.accent : pal.text_secondary);
                el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                  renderHeaderText(title, 13.f, 20.f, 500, el::Tk::kColorTextPrimary, true);
                  el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                  sf.size = 12.f;
                  sf.lineHeight = 18.f;
                  el::ui::TextProps stp{sub, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                  stp.fontSpec = &sf;
                  stp.maxLines = 2;
                  stp.ellipsis = true;
                  el::ui::Text(stp, el::Mod().fillMaxWidth());
                });
              });
        };
        el::ui::Dropdown(dp, [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fixedWidth(30.f).fixedHeight(32.f).alignItems(el::Align::Center)
                  .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
              pal.btn_primary_fill, pal.btn_primary_hover, 0.f, el::Color(0u), 0.f, nullptr,
              [&]() { renderDshIcon(DshIcon::ChevronDown, 12.f, pal.btn_primary_fg); });
        });
      });
}

void renderInstalledToolbar(const std::shared_ptr<AppController>& ctrl,
                            const PluginsHeaderBarProps& props,
                            const DshPalette& pal,
                            bool compact_icons_only) {
  el::ui::Row(el::Mod().gapSize(12.f).alignItems(el::Align::Center), [&]() {
    if (props.on_open_surface) {
      renderToolbarCapsuleBtn(
          pal, ctrl->tr(L"插槽", L"Slots"), false, compact_icons_only, false, 12.f,
          [&]() { renderDshIcon(DshIcon::LayersStack, 13.f, pal.text_secondary); },
          props.on_open_surface);
    }
    renderToolbarCapsuleBtn(
        pal, ctrl->tr(L"刷新", L"Refresh"), false, compact_icons_only, props.refreshing, 12.f,
        [&]() {
          if (props.refreshing) renderStateDot(SessionDotState::Ongoing, pal.accent, 13.f);
          else renderDshIcon(DshIcon::Refresh, 13.f, pal.text_secondary);
        },
        props.on_refresh);
    renderAddPluginToolbarAction(ctrl, props, pal, compact_icons_only);
  });
}

}  // namespace

float pluginHeaderCollapseDistance(bool has_tabs) noexcept {
  return has_tabs ? (kWithTabsRestHeight - kWithTabsCompactHeight)
                  : (kNoTabsRestHeight - kNoTabsCompactHeight);
}

float clampPluginHeaderScroll(float raw_offset, float prev_clamped, float collapse_dist) noexcept {
  const float max_d = std::max(0.f, collapse_dist);
  const float clamped = std::clamp(raw_offset, 0.f, max_d);
  // 端点精确落位；中间区间超 0.5px 才触发重组，越过折叠距离后保持恒定零重组
  if (clamped <= 0.f || clamped >= max_d) return (clamped != prev_clamped) ? clamped : prev_clamped;
  return (std::fabs(clamped - prev_clamped) > 0.5f) ? clamped : prev_clamped;
}

void renderPluginsHeaderBar(const std::shared_ptr<AppController>& ctrl,
                            const PluginsHeaderBarProps& props,
                            const DshPalette& pal) {
  const bool has_tabs = props.show_connectors_tab || props.show_market_tab;
  const float collapse_dist = pluginHeaderCollapseDistance(has_tabs);
  const float y = std::clamp(props.scroll_y, 0.f, collapse_dist);
  const float progress = (collapse_dist > 0.5f) ? std::clamp(y / collapse_dist, 0.f, 1.f) : 0.f;
  const bool is_compact = (y >= collapse_dist - 0.5f);
  const bool on_installed = (props.active_tab == "installed");

  const float col_w = std::min(960.f, std::max(280.f, resolveCenterPaneWidth(ctrl) - 48.f));
  const bool compact_icons_only = (col_w < 600.f);

  auto bar_vis = std::make_shared<HeaderBarVisual>();
  bar_vis->border_col = pal.border_card;
  bar_vis->show_border = is_compact;

  el::EmitSpec bar_spec;
  bar_spec.kind = el::ComponentKind::Box;
  bar_spec.layout = el::LayoutKind::Column;
  bar_spec.visual = std::move(bar_vis);
  bar_spec.drawOver = &drawHeaderBottomBorder;
  bar_spec.hitTestable = true;

  el::Emit(bar_spec, el::Mod().fillMaxWidth().background(pal.bg_canvas), [&]() {
    if (!has_tabs) {
      // 无 Tab 分支：保留 title 与工具栏，随 scroll_y 平滑裁切隐藏 intro
      const float paint_h = std::max(kNoTabsCompactHeight, kNoTabsRestHeight - y);
      const float top_pad = 28.f - 12.f * progress;
      const float intro_h = std::max(0.f, 24.f * (1.f - progress));
      const float intro_alpha = std::clamp(1.f - progress * 1.35f, 0.f, 1.f);

      el::ui::Row(
          el::Mod().fillMaxWidth().fixedHeight(paint_h).justifyContent(el::Justify::Center).clipContent(),
          [&]() {
            el::ui::Column(el::Mod().fixedWidth(col_w).padding(0.f, top_pad, 0.f, 0.f), [&]() {
              el::ui::Row(el::Mod().fillMaxWidth().gapSize(16.f).alignItems(el::Align::Center), [&]() {
                el::ui::Box(el::Mod().growWeight(1.f), [&]() {
                  renderHeaderText(props.title, 20.f, 28.f, 500, el::Tk::kColorTextPrimary, true);
                });
                if (on_installed) renderInstalledToolbar(ctrl, props, pal, compact_icons_only);
              });
              if (intro_h > 0.5f && intro_alpha > 0.01f) {
                // 使用 Column 默认左对齐承载副标题行，避免子 Row 的 alignItems(Center) 被 Box(Stack) 解释为水平居中
                el::ui::Column(
                    el::Mod().fillMaxWidth().fixedHeight(intro_h).padding(0.f, 4.f, 0.f, 0.f)
                        .opacity(intro_alpha).clipContent(),
                    [&]() { renderHeadingIntroRow(props, pal); });
              }
            });
          });
    } else {
      // 有 Tab 分支：title + intro 随 scroll_y 上移裁出，TabsSm 停靠顶行（上下 16px）
      const float paint_h = std::max(kWithTabsCompactHeight, kWithTabsRestHeight - y);
      const float heading_y = 28.f - y;
      const float heading_alpha = std::clamp(1.f - progress * 1.4f, 0.f, 1.f);
      const float tabs_y = 96.f - y;
      const float toolbar_y = 28.f - 11.f * progress;

      std::vector<SegmentedSliderItem> tab_items;
      tab_items.reserve(3);
      tab_items.push_back({"installed", std::wstring(ctrl->tr(L"已安装", L"Installed")), false});
      if (props.show_connectors_tab) {
        tab_items.push_back({"connectors", std::wstring(ctrl->tr(L"连接器", L"Connectors")), false});
      }
      if (props.show_market_tab) {
        tab_items.push_back({"discover", std::wstring(ctrl->tr(L"发现", L"Discover")), false});
      }

      el::ui::Row(
          el::Mod().fillMaxWidth().fixedHeight(paint_h).justifyContent(el::Justify::Center).clipContent(),
          [&]() {
            el::ui::Stack(el::Mod().fixedWidth(col_w).fixedHeight(paint_h).clipContent(), [&]() {
              if (heading_alpha > 0.01f) {
                el::Modifier hmod = el::Mod().fillMaxWidth().opacity(heading_alpha);
                if (heading_y >= 0.f) hmod.padding(0.f, heading_y, 0.f, 0.f);
                else hmod.translate(0.f, heading_y);
                emitPassthroughLayer(
                    el::LayoutKind::Column, std::move(hmod).gapSize(4.f),
                    [&]() {
                      renderHeaderText(props.title, 20.f, 28.f, 500, el::Tk::kColorTextPrimary, true);
                      renderHeadingIntroRow(props, pal);
                    },
                    progress >= 0.75f);
              }

              emitPassthroughLayer(
                  el::LayoutKind::Row,
                  el::Mod().fillMaxWidth().padding(0.f, std::max(16.f, tabs_y), 0.f, 0.f)
                      .alignItems(el::Align::Center),
                  [&]() {
                    renderDshSegmentedSlider(
                        SegmentedSliderPreset::TabsSm, tab_items, props.active_tab, pal,
                        props.on_tab_change, col_w < 372.f ? 0.f : 240.f);
                  });

              if (on_installed) {
                emitPassthroughLayer(
                    el::LayoutKind::Row,
                    el::Mod().fillMaxWidth().padding(0.f, std::max(16.f, toolbar_y), 0.f, 0.f)
                        .justifyContent(el::Justify::End).alignItems(el::Align::Center),
                    [&]() { renderInstalledToolbar(ctrl, props, pal, compact_icons_only); });
              }
            });
          });
    }

    // React 座位：插件页「添加」操作槽位（无条目时不占位）
    ctrl->uiPluginHost().renderSeat(pal, "plugins.add.actions", 32.f);
  });
}

}  // namespace dsh::ui
