#include "ui/views/plugins/plugins_header_bar.h"

#include "base/utf.h"
#include "plugin/host_api_dispatcher.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/plugins/plugins_workspace_model.h"
#include "ui/widgets/dsh_segmented_slider.h"
#include "ui/widgets/dsh_tooltip.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <memory>
#include <unordered_set>
#include <vector>

namespace dsh::ui {

namespace {

// 顶栏底缘 0.5px 滚动分隔线绘制载荷（依托容器 drawOver 绘制，不占布局高度）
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

void renderHeaderText(std::wstring_view text, float size, float line_h, int weight,
                      el::TokenId color_tok, bool single_line = false) {
  el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
  f.size = size;
  f.weight = weight;
  f.lineHeight = line_h;
  el::ui::TextProps tp{text, el::Tk::kFontBase, color_tok};
  tp.fontSpec = &f;
  if (single_line) { tp.wrap = false; tp.maxLines = 1; tp.ellipsis = true; }
  el::ui::Text(tp);
}

// 顶栏 28px 操作按钮（刷新、查看安装任务、添加插件主按钮，窄屏自动切图标模式）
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
                             .fixedHeight(28.f)
                             .gapSize(6.f)
                             .opacity(disabled ? 0.55f : 1.f)
                             .alignItems(el::Align::Center)
                             .justifyContent(el::Justify::Center)
                             .cursorShape(disabled ? el::CursorShape::NotAllowed : el::CursorShape::Hand);
        if (compact_icon_only) m.fixedWidth(28.f);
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

void renderAddPluginToolbarAction(const std::shared_ptr<AppController>& ctrl,
                                  const PluginsHeaderBarProps& props,
                                  const DshPalette& pal,
                                  bool compact_icons_only) {
  if (props.has_active_install_task) {
    renderToolbarCapsuleBtn(
        pal, ctrl->tr(L"查看安装任务", L"View installation"), true, compact_icons_only, false, 9.f,
        [&]() { renderDshIcon(DshIcon::PlusThin, 13.f, pal.btn_primary_fg); }, props.on_open_add_modal);
    return;
  }

  el::ui::Row(
      el::Mod().fixedHeight(28.f).background(pal.btn_primary_fill).radius(9.f)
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
        if (props.on_open_surface) {
          add_items.push_back({L"open_surface", std::wstring(ctrl->tr(L"插槽", L"Slots")), {}, false, true});
        }
        el::ui::DropdownProps dp;
        dp.items = &add_items;
        dp.placement = el::Placement::BelowEnd;
        dp.minWidth = 320.f;
        dp.itemHeight = 72.f;
        dp.onCommand = [open_add = props.on_open_add_modal, create_fn = props.on_create_plugin,
                        open_surface = props.on_open_surface](std::wstring cmd) {
          if (cmd == L"install_existing" && open_add) open_add();
          else if (cmd == L"create_plugin" && create_fn) create_fn();
          else if (cmd == L"open_surface" && open_surface) open_surface();
        };
        dp.itemSlot = [ctrl, pal](const el::ui::DropdownItem& item) {
          const bool is_creator = (item.key == L"create_plugin");
          const bool is_surface = (item.key == L"open_surface");
          const std::wstring_view title = is_surface
              ? ctrl->tr(L"插槽", L"Slots")
              : (is_creator ? ctrl->tr(L"让 Agent 创建插件", L"Let the agent create a plugin")
                            : ctrl->tr(L"安装第三方插件", L"Install a third-party plugin"));
          const std::wstring_view sub = is_surface
              ? ctrl->tr(L"查看插件注册的 React 组件页面", L"View React component pages registered by plugins")
              : (is_creator ? ctrl->tr(L"进入创造模式，制作属于你的 DSH 插件", L"Enter Creator mode and make your own DSH plugin")
                            : ctrl->tr(L"支持扩展包目录、安装包与官方隐藏插件", L"Supports local bundles, packages, and official plugins"));
          el::ui::Row(
              el::Mod().fillMaxWidth().fillMaxHeight().padding(12.f, 6.f).gapSize(10.f)
                  .alignItems(el::Align::Center).opacity(item.disabled ? 0.45f : 1.f),
              [&]() {
                renderDshIcon(is_surface ? DshIcon::LayersStack : (is_creator ? DshIcon::Sparkle : DshIcon::DownloadTray), 15.f,
                              (is_creator && !is_surface) ? pal.accent : pal.text_secondary);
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
              el::Mod().fixedWidth(28.f).fixedHeight(28.f).alignItems(el::Align::Center)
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
    renderToolbarCapsuleBtn(
        pal, ctrl->tr(L"刷新", L"Refresh"), false, compact_icons_only, props.refreshing, 9.f,
        [&]() {
          if (props.refreshing) renderStateDot(SessionDotState::Ongoing, pal.accent, 13.f);
          else renderDshIcon(DshIcon::Refresh, 13.f, pal.text_secondary);
        },
        props.on_refresh);
    renderAddPluginToolbarAction(ctrl, props, pal, compact_icons_only);
  });
}

}  // namespace

std::vector<std::pair<std::string, std::wstring>> collectPluginsContributedTabItems(bool english) {
  std::vector<std::pair<double, std::pair<std::string, std::wstring>>> ranked;
  std::unordered_set<std::string> seen_ids;
  const auto json_str = [](const nlohmann::json& obj, const char* key) -> std::string {
    if (!obj.is_object()) return {};
    const auto it = obj.find(key);
    return (it != obj.end() && it->is_string()) ? it->get<std::string>() : std::string{};
  };
  const nlohmann::json entries = plugin::HostApiDispatcher::surfaceSlotEntries();
  if (entries.is_array()) {
    for (const auto& e : entries) {
      if (json_str(e, "slot") != "plugins.tab") continue;
      const std::string id = json_str(e, "id");
      // surface 视图键以逗号与 # 分隔槽位和条目 id，含分隔符的 id 无法单独定位
      if (id.empty() || id.find_first_of("#,") != std::string::npos || !seen_ids.insert(id).second) continue;
      const auto item_it = e.find("item");
      const nlohmann::json item = (item_it != e.end() && item_it->is_object()) ? *item_it : e.value("fields", nlohmann::json::object());
      std::string label = json_str(item, english ? "labelEn" : "labelZh");
      if (label.empty()) label = json_str(item, "label");
      if (label.empty()) label = json_str(item, english ? "titleEn" : "titleZh");
      if (label.empty()) label = json_str(item, "title");
      if (label.empty()) label = id;
      double order = 0.0;
      if (const auto oit = e.find("order"); oit != e.end() && oit->is_number()) order = oit->get<double>();
      ranked.push_back({order, {"surface:" + id, utf::utf8ToWide(label)}});
    }
  }
  std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<std::pair<std::string, std::wstring>> out;
  out.reserve(ranked.size());
  for (auto& r : ranked) out.push_back(std::move(r.second));
  return out;
}

void renderPluginsHeaderBar(const std::shared_ptr<AppController>& ctrl,
                            const PluginsHeaderBarProps& props,
                            const DshPalette& pal) {
  // 标签顺序：我的 → 第三方 plugins.tab 标签 → 发现（仅 1 个标签时显示页面标题）
  std::vector<SegmentedSliderItem> tab_items;
  tab_items.push_back({"installed", std::wstring(ctrl->tr(L"我的", L"My plugins")), false});
  for (const auto& extra : props.third_party_tabs) tab_items.push_back({extra.first, extra.second, false});
  if (props.show_market_tab) {
    tab_items.push_back({"discover", std::wstring(ctrl->tr(L"发现", L"Discover")), false});
  }
  const bool has_tabs = (tab_items.size() >= 2);
  const bool on_installed = (props.active_tab == "installed");
  const float pane_w = resolveCenterPaneWidth(ctrl);
  const bool compact_icons_only = (pane_w < 600.f);

  auto bar_vis = std::make_shared<HeaderBarVisual>();
  bar_vis->border_col = pal.border_hairline;
  bar_vis->show_border = pluginWorkspaceHeaderDividerVisible(props.scroll_y);

  el::EmitSpec bar_spec;
  bar_spec.kind = el::ComponentKind::Box;
  bar_spec.layout = el::LayoutKind::Column;
  bar_spec.visual = std::move(bar_vis);
  bar_spec.drawOver = &drawHeaderBottomBorder;
  bar_spec.hitTestable = true;

  el::Emit(bar_spec, el::Mod().fillMaxWidth().background(pal.bg_canvas), [&]() {
    el::ui::Row(el::Mod().fillMaxWidth().fixedHeight(kPluginWorkspaceHeaderHeight)
                    .padding(16.f, 0.f, 16.f, 0.f).gapSize(12.f).alignItems(el::Align::Center),
                [&]() {
      el::ui::Row(el::Mod().growWeight(1.f).alignItems(el::Align::Center).clipContent(), [&]() {
        if (has_tabs) {
          const float max_cap = tab_items.size() > 3 ? 520.f : 360.f;
          const float tabs_max_w = std::clamp(pane_w - 300.f, 220.f, max_cap);
          renderDshSegmentedSlider(SegmentedSliderPreset::TabsSm, tab_items, props.active_tab, pal,
                                   props.on_tab_change, tabs_max_w);
        } else {
          renderHeaderText(props.title, 20.f, 28.f, 500, el::Tk::kColorTextPrimary, true);
        }
      });
      if (on_installed) renderInstalledToolbar(ctrl, props, pal, compact_icons_only);
    });

    // React 座位：插件页「添加」操作槽位（无条目时不占位）
    ctrl->uiPluginHost().renderSeat(pal, "plugins.add.actions", 32.f);
  });
}

}  // namespace dsh::ui
