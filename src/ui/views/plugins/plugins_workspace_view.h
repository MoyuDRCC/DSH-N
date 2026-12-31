#pragma once

// 插件已安装工作区左侧导航与欢迎空态渲染（随 plugins_view.cpp 内联编译，避免新增构建目标）。

#include "base/utf.h"
#include "el/ui.h"
#include "plugin/plugin_types.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/plugins/connectors_tab_view.h"
#include "ui/views/plugins/plugins_views.h"
#include "ui/views/plugins/plugins_workspace_model.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::ui {

struct PluginWorkspaceNavCallbacks {
  std::function<void(const PluginWorkspaceEntry&)> on_select;
  std::function<void()> on_open_more;
  std::function<void()> on_add_custom_server;
  std::function<void()> on_import_connectors;
  std::function<bool(const std::string&)> is_group_expanded;
  std::function<void(const std::string&)> on_toggle_group;
};

// 窄屏列表与详情往返时的焦点锚点：当前选中条目、列表首条目、详情返回按钮
struct PluginWorkspaceFocusRefs {
  el::NodeRef selected_entry{};
  el::NodeRef first_entry{};
  el::NodeRef back_button{};
};

inline uint64_t pluginWorkspaceHash(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

inline void renderPluginWorkspaceText(std::wstring_view text, float size, int weight,
                                      el::TokenId color_tok, el::Modifier mod = {},
                                      bool one_line = false, el::Align align = el::Align::Start) {
  el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
  f.size = size;
  f.weight = weight;
  f.lineHeight = 0.f;
  el::ui::TextProps tp{text, el::Tk::kFontBase, color_tok};
  tp.fontSpec = &f;
  tp.align = align;
  if (one_line) {
    tp.maxLines = 1;
    tp.ellipsis = true;
  }
  el::ui::Text(tp, std::move(mod));
}

inline std::wstring pluginWorkspaceLocalizedLabel(const plugin::PluginRuntimeInfo& p, bool /*en*/) {
  std::wstring label = translateUtf8Pair(p.manifest.name_zh, p.manifest.name_en);
  if (label.empty()) label = utf::utf8ToWide(p.manifest.id);
  return label;
}

inline PluginWorkspaceEntry makePluginWorkspaceEntry(const plugin::PluginRuntimeInfo& p, bool en,
                                                     PluginWorkspaceEntryKind kind) {
  PluginWorkspaceEntry entry;
  entry.kind = kind;
  entry.key = pluginWorkspacePackageSelectionKey(p.manifest.id);
  entry.label = pluginWorkspaceLocalizedLabel(p, en);
  entry.icon = p.manifest.icon;
  entry.enabled = p.enabled_intent || p.state == plugin::PluginState::Active;
  auto add_title = [&entry](const std::string& title) {
    if (title.empty()) return;
    std::wstring w = utf::utf8ToWide(title);
    if (std::find(entry.search_titles.begin(), entry.search_titles.end(), w) == entry.search_titles.end()) {
      entry.search_titles.push_back(std::move(w));
    }
  };
  add_title(p.manifest.name_zh);
  add_title(p.manifest.name_en);
  add_title(p.manifest.package_name);
  return entry;
}

// 从插件运行时清单构建工作区左侧分组；Connectors 分组由 connectors_tab_view 汇总官方与自定义条目
inline std::vector<PluginWorkspaceGroup> buildPluginWorkspaceGroups(
    const std::shared_ptr<AppController>& ctrl,
    const std::vector<plugin::PluginRuntimeInfo>& all_plugins,
    bool show_connectors_tab) {
  std::vector<PluginWorkspaceGroup> groups;
  if (!ctrl) return groups;
  const bool en = ctrl->isEnglish();
  std::vector<const plugin::PluginRuntimeInfo*> basics, pinned_exps, bundles;
  size_t eligible_exps_count = 0;

  for (const auto& p : all_plugins) {
    if (p.manifest.hidden_from_manager) continue;
    if (p.manifest.official_connector) {
      // Connectors 分区接管官方连接器；未启用连接器分区时才把已安装连接器留在已安装分组。
      if (p.installed && !show_connectors_tab) bundles.push_back(&p);
      continue;
    }
    if (p.manifest.source == plugin::PluginSource::Bundle) {
      bundles.push_back(&p);
    } else if (!p.manifest.experimental && !p.manifest.on_demand_official &&
               p.manifest.listed_by_default && p.manifest.source == plugin::PluginSource::Builtin) {
      basics.push_back(&p);
    } else if (plugin::isOptionalPluginListed(p)) {
      ++eligible_exps_count;
      if (p.manifest.listed_by_default || p.state == plugin::PluginState::Active || p.enabled_intent) {
        pinned_exps.push_back(&p);
      }
    }
  }

  std::stable_sort(basics.begin(), basics.end(), [](const auto* a, const auto* b) {
    return pluginBuiltinSettingRank(a->manifest.id) < pluginBuiltinSettingRank(b->manifest.id);
  });
  std::stable_sort(pinned_exps.begin(), pinned_exps.end(), [](const auto* a, const auto* b) {
    return pluginOptionalPluginRank(a->manifest.id) < pluginOptionalPluginRank(b->manifest.id);
  });
  // 已安装包保持 Host 清单顺序，不再按名称重排

  if (!bundles.empty()) {
    PluginWorkspaceGroup g;
    g.id = "installed";
    g.label = ctrl->tr(L"已安装", L"Installed");
    for (const auto* p : bundles) g.entries.push_back(makePluginWorkspaceEntry(*p, en, PluginWorkspaceEntryKind::InstalledPackage));
    groups.push_back(std::move(g));
  }
  if (!basics.empty()) {
    PluginWorkspaceGroup g;
    g.id = "builtin";
    g.label = ctrl->tr(L"内置", L"Built-in");
    for (const auto* p : basics) g.entries.push_back(makePluginWorkspaceEntry(*p, en, PluginWorkspaceEntryKind::BuiltinSetting));
    groups.push_back(std::move(g));
  }
  if (show_connectors_tab) {
    PluginWorkspaceGroup g;
    g.id = "connectors";
    g.label = ctrl->tr(L"连接器", L"Connectors");
    g.has_connector_actions = true;
    g.entries = collectConnectorsWorkspaceEntries(ctrl, ctrl->connectorsController());
    groups.push_back(std::move(g));
  }
  if (eligible_exps_count > 0) {
    PluginWorkspaceGroup g;
    g.id = "experimental";
    g.label = ctrl->tr(L"实验性", L"Experimental");
    g.has_more = true;
    for (const auto* p : pinned_exps) g.entries.push_back(makePluginWorkspaceEntry(*p, en, PluginWorkspaceEntryKind::Experimental));
    groups.push_back(std::move(g));
  }
  return sortPluginWorkspaceGroups(std::move(groups));
}

inline std::string pluginWorkspaceEntryArtworkId(const PluginWorkspaceEntry& entry) {
  if (entry.kind == PluginWorkspaceEntryKind::CustomServer) return "__custom_mcp__";
  if (entry.key.starts_with(kPluginWorkspaceSelectionConnectorPrefix)) {
    return pluginWorkspaceKeyTarget(entry.key, kPluginWorkspaceSelectionConnectorPrefix);
  }
  return pluginWorkspaceKeyTarget(entry.key, kPluginWorkspaceSelectionPackagePrefix);
}

inline el::NodeRef renderPluginWorkspaceEntryRow(const PluginWorkspaceEntry& entry,
                                                 std::string_view selected_key,
                                                 const DshPalette& pal,
                                                 const PluginWorkspaceNavCallbacks& callbacks) {
  const bool selected = (entry.key == selected_key);
  const el::TokenId fg = entry.enabled ? el::Tk::kColorTextPrimary : el::Tk::kColorTextPlaceholder;
  el::NodeRef row_ref{};
  el::ui::Key(pluginWorkspaceHash("workspace_entry:" + entry.key), [&]() {
    // 外层锚点容器不参与命中，仅用于把焦点恢复到该条目
    el::EmitSpec wrap;
    wrap.kind = el::ComponentKind::Box;
    wrap.layout = el::LayoutKind::Stack;
    wrap.hitTestable = false;
    row_ref = el::Emit(wrap, el::Mod().fillMaxWidth(), [&]() {
      renderHoverSurface(
          el::LayoutKind::Row,
          el::Mod().fillMaxWidth().fixedHeight(kPluginWorkspaceRowHeight).padding(6.f, 5.f).gapSize(6.f)
              .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand).clipContent(),
          selected ? pal.bg_hover : el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
          el::ui::makeActivatableHandler([callbacks, entry]() {
            if (callbacks.on_select) callbacks.on_select(entry);
          }),
          [&]() {
            const std::string art_id = pluginWorkspaceEntryArtworkId(entry);
            const std::string icon_name = entry.kind == PluginWorkspaceEntryKind::CustomServer ? std::string{} : entry.icon;
            renderPluginArtworkTile(art_id, icon_name, pal, kPluginWorkspaceRowIconBox, 18.f, 8.f);
            renderPluginWorkspaceText(entry.label, 13.f, 400, fg, el::Mod().growWeight(1.f), true);
          },
          pal.bg_active, true);
    });
  });
  return row_ref;
}

inline void renderPluginWorkspaceActionIcon(DshIcon icon, std::wstring_view tooltip,
                                            const DshPalette& pal, std::function<void()> on_click) {
  renderDshTooltip(tooltip, el::Placement::BelowCenter, [&]() {
    renderHoverSurface(
        el::LayoutKind::Row,
        el::Mod().fixedWidth(22.f).fixedHeight(22.f).alignItems(el::Align::Center)
            .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
        el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
        el::ui::makeActivatableHandler(std::move(on_click)),
        [&]() { renderDshIcon(icon, 14.f, pal.text_secondary); }, pal.bg_active, true);
  });
}

inline void renderPluginWorkspaceSidebar(const std::shared_ptr<AppController>& ctrl,
                                         const std::vector<PluginWorkspaceGroup>& groups,
                                         const std::wstring& query,
                                         std::string_view selected_key,
                                         const DshPalette& pal,
                                         std::function<void(std::wstring)> on_search_change,
                                         const PluginWorkspaceNavCallbacks& callbacks,
                                         bool compact,
                                         PluginWorkspaceFocusRefs* focus_refs) {
  const std::vector<PluginWorkspaceGroup> filtered = filterPluginWorkspaceGroups(groups, query);
  // 宽度由外层容器决定；窄屏单栏时左右各留 20px 页面边距
  if (focus_refs) {
    focus_refs->selected_entry = {};
    focus_refs->first_entry = {};
  }
  el::Modifier root_mod = el::Mod().fillMaxWidth().fillMaxHeight();
  if (compact) root_mod.padding(20.f, 0.f, 20.f, 0.f);
  el::ui::Column(std::move(root_mod), [&]() {
    // 搜索框固定在左栏顶部，不随导航分组滚动
    el::ui::Column(el::Mod().fillMaxWidth().padding(14.f, 14.f, 14.f, 10.f), [&]() {
      el::ui::Row(el::Mod().fillMaxWidth().fixedHeight(kPluginWorkspaceSearchHeight)
                      .border(pal.border_l4, 0.5f).radius(9.f)
                      .padding(7.f, 0.f, 4.f, 0.f).alignItems(el::Align::Center),
                  [&]() {
        el::ui::InputProps ip;
        ip.value = query;
        ip.placeholder = ctrl->tr(L"搜索插件名称", L"Search plugin names");
        ip.clearable = true;
        ip.borderless = true;
        ip.transparent = true;
        ip.focusRing = false;
        ip.size = el::ControlSize::Sm;
        ip.prefixIcon = L"search";
        ip.padX = 4.f;
        ip.minHeight = 28.f;
        ip.fontSize = 13.f;
        ip.onChange = [on_search_change](std::wstring value) {
          if (on_search_change) on_search_change(std::move(value));
        };
        ip.onKeyDown = [on_search_change](el::Event& ev) -> bool {
          if (ev.vk == el::Key::kEscape) {
            if (on_search_change) on_search_change(std::wstring{});
            return true;
          }
          return false;
        };
        el::ui::Input(ip, el::Mod().growWeight(1.f));
      });
    });

    el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().growWeight(1.f), [&]() {
      el::ui::Column(el::Mod().fillMaxWidth().padding(10.f, 4.f, 10.f, 24.f).gapSize(24.f), [&]() {
        if (pluginWorkspaceSearchEmpty(filtered, query)) {
          renderPluginWorkspaceText(ctrl->tr(L"未找到匹配的插件", L"No matching plugins found"), 13.f, 400,
                                    el::Tk::kColorTextPlaceholder,
                                    el::Mod().fillMaxWidth().padding(6.f, 4.f), true, el::Align::Start);
        }
        for (const auto& group : filtered) {
          el::ui::Key(pluginWorkspaceHash("workspace_group:" + group.id), [&]() {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
              el::ui::Row(el::Mod().fillMaxWidth().fixedHeight(24.f).padding(6.f, 0.f).gapSize(4.f)
                              .alignItems(el::Align::Center),
                          [&]() {
                renderPluginWorkspaceText(group.label, 14.f, 400, el::Tk::kColorTextPlaceholder,
                                          el::Mod().growWeight(1.f), true);
                if (group.has_connector_actions) {
                  el::ui::Row(el::Mod().gapSize(2.f).alignItems(el::Align::Center), [&]() {
                    renderPluginWorkspaceActionIcon(DshIcon::PlusThin,
                                                   ctrl->tr(L"添加 MCP 服务器", L"Add MCP server"), pal,
                                                   callbacks.on_add_custom_server);
                    renderPluginWorkspaceActionIcon(DshIcon::DownloadTray,
                                                   ctrl->tr(L"导入 MCP 服务器", L"Import MCP servers"), pal,
                                                   callbacks.on_import_connectors);
                  });
                }
              });
              const bool searching = !pluginWorkspaceSearchFold(query).empty();
              const bool expanded = !searching && callbacks.is_group_expanded && callbacks.is_group_expanded(group.id);
              const auto visible_entries = pluginWorkspaceVisibleGroupEntries(group, expanded, searching, selected_key);
              for (const auto& entry : visible_entries) {
                const el::NodeRef row_ref = renderPluginWorkspaceEntryRow(entry, selected_key, pal, callbacks);
                if (focus_refs) {
                  if (!focus_refs->first_entry.valid()) focus_refs->first_entry = row_ref;
                  if (entry.key == selected_key) focus_refs->selected_entry = row_ref;
                }
              }
              if (pluginWorkspaceGroupToggleVisible(group, searching)) {
                el::ui::Key(pluginWorkspaceHash("workspace_fold:" + group.id), [&]() {
                  const size_t hidden_n = group.entries.size() - kPluginWorkspaceCollapsedVisibleCount;
                  const std::wstring label = expanded
                      ? std::wstring(ctrl->tr(L"收起", L"Show less"))
                      : (std::wstring(ctrl->tr(L"展开全部", L"Show all")) + L" (" + std::to_wstring(hidden_n) + L")");
                  const std::string gid = group.id;
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod().fillMaxWidth().fixedHeight(kPluginWorkspaceRowHeight).padding(6.f, 5.f)
                          .gapSize(4.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                      el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                      el::ui::makeActivatableHandler([callbacks, gid]() { if (callbacks.on_toggle_group) callbacks.on_toggle_group(gid); }),
                      [&]() {
                        renderPluginWorkspaceText(label, 12.5f, 400, el::Tk::kColorTextSecondary, el::Mod().growWeight(1.f), true);
                        renderDshIcon(expanded ? DshIcon::ChevronUp : DshIcon::ChevronDown, 13.f, pal.text_tertiary);
                      },
                      pal.bg_active, true);
                });
              }
              if (group.has_more && pluginWorkspaceSearchFold(query).empty()) {
                el::ui::Key(pluginWorkspaceHash("workspace_more:" + group.id), [&]() {
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod().fillMaxWidth().fixedHeight(kPluginWorkspaceRowHeight).padding(6.f, 5.f)
                          .gapSize(4.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                      el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                      el::ui::makeActivatableHandler(callbacks.on_open_more),
                      [&]() {
                        renderPluginWorkspaceText(ctrl->tr(L"更多", L"More"), 13.f, 400,
                                                  el::Tk::kColorTextSecondary, el::Mod().growWeight(1.f), true);
                        renderDshIcon(DshIcon::ChevronRight, 13.f, pal.text_tertiary);
                      },
                      pal.bg_active, true);
                });
              }
            });
          });
        }
      });
    });
  });
}

// 由工作区选择键恢复初始子路由：官方连接器/自定义 MCP/分区选择统一走 List 路由由 selected_key 渲染右侧详情。
inline PluginViewRoute initialPluginWorkspaceRouteForSelection(std::string_view key) {
  PluginViewRoute r;
  if (key.starts_with(kPluginWorkspaceSelectionPackagePrefix)) {
    r.kind = PluginViewRoute::Kind::PackageDetail;
    r.target_id = pluginWorkspaceKeyTarget(key, kPluginWorkspaceSelectionPackagePrefix);
  }
  return r;
}

// 第三方 plugins.tab 标签正文：按 plugins.tab#<entry_id> 视图嵌入该条目的 React Surface（不占左侧导航，不显示座位头）
inline void renderPluginWorkspaceThirdPartyTab(const std::shared_ptr<AppController>& ctrl,
                                               std::string_view entry_id, const DshPalette& pal) {
  el::ui::Column(el::Mod().fillMaxWidth().fillMaxHeight().growWeight(1.f).background(pal.bg_canvas).clipContent(), [&]() {
    if (!ctrl || entry_id.empty()) return;
    auto surface = ctrl->uiPluginHost().seatSurface("plugins.tab#" + std::string(entry_id));
    if (!surface) {
      renderPluginWorkspaceText(ctrl->tr(L"插件界面不可用", L"Plugin surface unavailable"), 13.f, 400,
                                el::Tk::kColorTextSecondary, el::Mod().padding(24.f), true);
      return;
    }
    surface->bindToCurrentWindow();
    el::ui::NativeWebViewProps wp;
    wp.controller = surface->controller();
    wp.visible = !ctrl->isModalObscuringWebView();
    wp.showToolbar = false;
    wp.devTools = true;
    wp.airspaceAutoHide = true;
    el::ui::NativeWebView(wp, el::Mod().fillMaxWidth().growWeight(1.f));
  });
}

// 首次进入或未选中条目时的右侧欢迎空态（120px 方形拼图插画 + 居中标题/说明）
inline void renderPluginWorkspaceWelcome(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 36.f, 0.f, 0.f).alignItems(el::Align::Center), [&]() {
    el::ui::Box(el::Mod().fixedWidth(kPluginWorkspaceWelcomeArtworkSize).fixedHeight(kPluginWorkspaceWelcomeArtworkSize)
                    .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                [&]() {
      // 后置拼图左缘露出，前景圆角方块承载主拼图插画
      el::ui::Box(el::Mod().fixedWidth(96.f).fixedHeight(96.f).background(pal.bg_hover).radius(24.f)
                      .translate(-10.f, 8.f), []() {});
      el::ui::Box(el::Mod().fixedWidth(kPluginWorkspaceWelcomeArtworkSize).fixedHeight(kPluginWorkspaceWelcomeArtworkSize)
                      .background(pal.bg_module_platform).border(pal.border_hairline, 0.5f).radius(28.f)
                      .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                  [&]() { renderDshIcon(DshIcon::Puzzle, 68.f, pal.accent.withAlpha(0.88f)); });
    });
    renderPluginWorkspaceText(ctrl->tr(L"管理和配置你的插件", L"Manage and configure your plugins"), 16.f, 500,
                              el::Tk::kColorTextPrimary,
                              el::Mod().fillMaxWidth().padding(0.f, 12.f, 0.f, 0.f), false, el::Align::Center);
    renderPluginWorkspaceText(ctrl->tr(L"在这里配置官方插件，安装和管理其他插件",
                                       L"Configure official plugins; install and manage other plugins here."),
                              14.f, 400, el::Tk::kColorTextPlaceholder,
                              el::Mod().fillMaxWidth().maxSize(420.f, el::kInfinity).padding(0.f, 8.f, 0.f, 0.f),
                              false, el::Align::Center);
  });
}

}  // namespace dsh::ui
