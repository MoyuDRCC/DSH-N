#include "ui/views/plugins/plugins_views.h"

#include "base/utf.h"
#include "ui/state/connectors_controller.h"
#include "ui/views/settings/models_auxiliary.h"
#include "ui/views/plugins/connector_account_view.h"
#include "ui/views/plugins/connector_preview_image.h"
#include "ui/views/plugins/plugin_form_primitives.h"
#include "ui/views/plugins/plugins_workspace_model.h"
#include "ui/widgets/form_controls.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace dsh::ui {
namespace {

bool stopCompRowClickBubble(el::Event& ev) {
  if (((ev.type == el::EventType::PointerDown || ev.type == el::EventType::PointerUp) && ev.button == 0) ||
      (ev.type == el::EventType::KeyDown && (ev.vk == el::Key::kEnter || ev.vk == el::Key::kSpace))) {
    ev.stop();
    return true;
  }
  return false;
}

// 校验返回目标标签页当前是否依然激活，未激活时安全回退至 "installed"
std::string resolveSafeReturnTab(const std::shared_ptr<AppController>& ctrl, std::string_view tab) {
  if (tab == "connectors" && ctrl->pluginManager().isActive("connectors")) return "connectors";
  if (tab == "discover" && ctrl->pluginManager().isActive("plugin-market")) return "discover";
  return "installed";
}

// 切换插件内单个组件的启用状态并持久化 __disabled_components 列表
void togglePluginComponent(const std::shared_ptr<AppController>& ctrl, const std::string& pid,
                           const nlohmann::json& user_cfg, const std::string& comp_key, bool next_on) {
  std::vector<std::string> next_arr;
  if (user_cfg.is_object() && user_cfg.contains("__disabled_components") && user_cfg["__disabled_components"].is_array()) {
    for (const auto& item : user_cfg["__disabled_components"]) {
      if (!item.is_string()) continue;
      const std::string& k = item.get_ref<const std::string&>();
      if (!k.empty() && k != comp_key && std::find(next_arr.begin(), next_arr.end(), k) == next_arr.end()) next_arr.push_back(k);
    }
  }
  if (!next_on) next_arr.push_back(comp_key);
  ctrl->savePluginConfig(pid, nlohmann::json{{"__disabled_components", next_arr}});
}

// 生成组件统计汇总文案（共 N 项 · M 运行中 · K 已关闭 · F 异常）
std::wstring formatComponentsSummary(const std::vector<const plugin::PluginComponentInfo*>& items,
                                     plugin::PluginState plugin_state, bool en) {
  const bool active = (plugin_state == plugin::PluginState::Active);
  const bool failed = (plugin_state == plugin::PluginState::Failed);
  size_t running_cnt = 0, off_cnt = 0, fail_cnt = 0;
  for (const auto* c : items) {
    if (c->toggleable && !c->enabled) ++off_cnt;
    else if (active) ++running_cnt;
    else if (failed) ++fail_cnt;
  }
  std::wstring out = en ? (std::to_wstring(items.size()) + L" total") : (L"共 " + std::to_wstring(items.size()) + L" 项");
  if (running_cnt > 0) out += en ? (L" · " + std::to_wstring(running_cnt) + L" running") : (L" · " + std::to_wstring(running_cnt) + L" 运行中");
  if (off_cnt > 0) out += en ? (L" · " + std::to_wstring(off_cnt) + L" off") : (L" · " + std::to_wstring(off_cnt) + L" 已关闭");
  if (fail_cnt > 0) out += en ? (L" · " + std::to_wstring(fail_cnt) + L" failed") : (L" · " + std::to_wstring(fail_cnt) + L" 异常");
  return out;
}

bool matchesComponentFilter(const plugin::PluginComponentInfo& c, std::wstring_view q) {
  return q.empty() || containsInsensitiveW(utf::utf8ToWide(c.id), q) ||
         containsInsensitiveW(utf::utf8ToWide(c.detail), q) ||
         (!c.detail_zh.empty() && containsInsensitiveW(utf::utf8ToWide(c.detail_zh), q));
}

std::wstring resolveComponentDisplayTitle(std::string_view plugin_id, std::string_view comp_id) {
  if (plugin_id == "forge") {
    if (comp_id == "forge-github") return L"GitHub";
    if (comp_id == "forge-gitlab") return L"GitLab";
  }
  return utf::utf8ToWide(comp_id);
}

// 渲染单个分类的组件列表卡片（汇总统计、停用态只读预览、支持 has_config_page 跳转至 RowDetail）
void renderComponentRowsSection(const std::shared_ptr<AppController>& ctrl, const plugin::PluginRuntimeInfo& p,
                                const DshPalette& pal, std::string_view group_key, std::wstring_view group_title,
                                const std::vector<const plugin::PluginComponentInfo*>& raw_items,
                                const std::vector<const plugin::PluginComponentInfo*>& shown_items,
                                const PluginViewRoute& cur_route, el::State<PluginViewRoute> route) {
  if (shown_items.empty()) return;
  const bool en = ctrl->isEnglish();
  const bool plugin_active = (p.state == plugin::PluginState::Active);
  const bool allow_comp_toggle = p.enabled_intent;

  el::ui::Key(pluginFormKeyHash("detail:rows_group:" + std::string(group_key)), [&]() {
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
      renderPluginDetailSectionTitle(group_title, formatComponentsSummary(raw_items, p.state, en));
      el::ui::Column(
          el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 1.f).radius(12.f).padding(8.f, 4.f),
          [&]() {
            for (size_t idx = 0; idx < shown_items.size(); ++idx) {
              const auto& comp = *shown_items[idx];
              const std::wstring cid = utf::utf8ToWide(comp.id);
              const std::string& desc_u8 = en ? comp.detail : (comp.detail_zh.empty() ? comp.detail : comp.detail_zh);
              const std::wstring cdet = utf::utf8ToWide(desc_u8);
              const std::string comp_key = comp.kind + ":" + comp.id;
              const bool comp_running = comp.toggleable ? (plugin_active && comp.enabled) : plugin_active;
              const bool has_cfg = comp.has_config_page;

              auto openRowDetail = [route, pid = p.manifest.id, from_more = cur_route.from_more,
                                    ret_tab = cur_route.return_tab, rid = comp.id]() mutable {
                route.set({PluginViewRoute::Kind::RowDetail, pid, from_more, ret_tab, rid});
              };

              auto rowContent = [&]() {
                renderPluginArtworkTile("__component_row__", {}, pal, 40.f, 30.f, 8.f);
                el::ui::Column(el::Mod().growWeight(1.f).gapSize(3.f), [&]() {
                  renderPluginDetailText(cid, 13.5f, 500, el::Tk::kColorTextPrimary);
                  if (!cdet.empty()) renderPluginDetailText(cdet, 12.5f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
                });
                el::ui::Row(el::Mod().gapSize(10.f).alignItems(el::Align::Center), [&]() {
                  el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                    renderPluginStateDot(comp_running ? pal.success : pal.text_muted, 7.f);
                    const std::wstring_view st_lbl =
                        (!comp.toggleable)
                            ? (plugin_active ? ctrl->tr(L"运行中", L"Active") : ctrl->tr(L"未运行", L"Not running"))
                            : (!comp.enabled
                                   ? ctrl->tr(L"已关闭", L"Off")
                                   : (plugin_active ? ctrl->tr(L"运行中", L"Active") : ctrl->tr(L"未运行", L"Not running")));
                    renderPluginDetailText(st_lbl, 12.5f, 400, el::Tk::kColorTextSecondary);
                  });

                  // 子组件配置入口：醒目可点击标签 + 右箭头，跳转至三级 RowDetail 页
                  if (has_cfg) {
                    el::ui::Row(el::Mod().fixedHeight(24.f).padding(8.f, 0.f).gapSize(3.f)
                                    .background(pal.bg_preview_badge).radius(6.f).alignItems(el::Align::Center),
                                [&]() {
                                  renderPluginDetailText(ctrl->tr(L"配置", L"Configure"), 12.f, 500, el::Tk::kColorPrimary);
                                  renderDshIcon(DshIcon::ChevronRight, 13.f, pal.accent);
                                });
                  }

                  // 仅当插件启用意图开启且组件允许独立启停时渲染行尾开关；停用态只读预览
                  if (allow_comp_toggle && comp.toggleable) {
                    el::ui::Box(el::Mod().alignItems(el::Align::Center), &stopCompRowClickBubble, [&]() {
                      el::ui::Key(pluginFormKeyHash("comp_sw:" + comp_key), [&]() {
                        el::ui::SwitchProps csw;
                        csw.checked = comp.enabled;
                        csw.onChange = [ctrl, pid = p.manifest.id, user_cfg = p.user_config, comp_key](bool next_on) {
                          togglePluginComponent(ctrl, pid, user_cfg, comp_key, next_on);
                        };
                        el::ui::Switch(csw);
                      });
                    });
                  }
                });
              };

              el::ui::Key(pluginFormKeyHash("comp:" + comp_key), [&]() {
                el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
                  const float row_alpha = (!comp.toggleable || comp.enabled) ? 1.f : 0.65f;
                  if (has_cfg) {
                    renderHoverSurface(
                        el::LayoutKind::Row,
                        el::Mod().fillMaxWidth().padding(8.f, 11.f).gapSize(14.f).alignItems(el::Align::Center)
                            .opacity(row_alpha).cursorShape(el::CursorShape::Hand),
                        el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                        el::ui::makeActivatableHandler(openRowDetail), rowContent, pal.bg_active, true);
                  } else {
                    el::ui::Row(el::Mod().fillMaxWidth().padding(8.f, 11.f).gapSize(14.f)
                                    .alignItems(el::Align::Center).opacity(row_alpha), rowContent);
                  }
                  if (idx + 1 < shown_items.size()) {
                    el::ui::Box(el::Mod().fillMaxWidth().padding(8.f, 0.f), [&]() {
                      el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
                    });
                  }
                });
              });
            }
          });
    });
  });
}

// 渲染插件全部组件区块（统一汇总统计条 + 总数 > 10 合并全局筛选框 + 按类分组）
void renderPluginComponentsArea(const std::shared_ptr<AppController>& ctrl, const plugin::PluginRuntimeInfo& p,
                                const DshPalette& pal, const PluginViewRoute& cur_route,
                                el::State<PluginViewRoute> route) {
  if (p.components.empty()) {
    el::ui::Key(pluginFormKeyHash("detail:empty_components"), [&]() {
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
        renderPluginDetailSectionTitle(ctrl->tr(L"包含的组件", L"Components"));
        renderPluginDetailText(
            ctrl->tr(L"该插件通过后台服务或事件钩子运行，未声明独立工具组件。",
                     L"This plugin runs via background services or hooks without standalone tool components."),
            13.f, 400, el::Tk::kColorTextSecondary);
      });
    });
    return;
  }

  el::ui::Key(pluginFormKeyHash("detail:components_area:" + p.manifest.id), [&]() {
    auto comp_filter = el::ui::UseState(std::wstring{});
    const bool en = ctrl->isEnglish();
    const bool show_global_filter = p.components.size() > 10;
    const std::wstring q = show_global_filter ? trimWideCopy(comp_filter.get()) : std::wstring{};

    std::vector<const plugin::PluginComponentInfo*> all_ptrs;
    std::vector<const plugin::PluginComponentInfo*> tools_raw, cmds_raw, skills_raw, hooks_raw;
    std::vector<const plugin::PluginComponentInfo*> tools_shown, cmds_shown, skills_shown, hooks_shown;
    all_ptrs.reserve(p.components.size());

    for (const auto& c : p.components) {
      all_ptrs.push_back(&c);
      const bool hit = matchesComponentFilter(c, q);
      if (c.kind == "tool" || c.kind == "mcp") { tools_raw.push_back(&c); if (hit) tools_shown.push_back(&c); }
      else if (c.kind == "command") { cmds_raw.push_back(&c); if (hit) cmds_shown.push_back(&c); }
      else if (c.kind == "skill") { skills_raw.push_back(&c); if (hit) skills_shown.push_back(&c); }
      else { hooks_raw.push_back(&c); if (hit) hooks_shown.push_back(&c); }
    }

    el::ui::Column(el::Mod().fillMaxWidth().gapSize(14.f), [&]() {
      renderPluginDetailSectionTitle(ctrl->tr(L"包含的组件", L"Components"),
                                     formatComponentsSummary(all_ptrs, p.state, en));
      if (show_global_filter) {
        el::ui::Key(pluginFormKeyHash("detail:global_comp_filter"), [&]() {
          el::ui::InputProps fi;
          fi.value = comp_filter.get();
          fi.placeholder = ctrl->tr(L"筛选组件…", L"Filter components…");
          fi.clearable = true;
          fi.size = el::ControlSize::Sm;
          fi.onChange = [comp_filter](std::wstring v) mutable { comp_filter.set(std::move(v)); };
          el::ui::Input(fi, el::Mod().fillMaxWidth());
        });
      }

      if (tools_shown.size() + cmds_shown.size() + skills_shown.size() + hooks_shown.size() == 0) {
        renderPluginDetailText(ctrl->tr(L"没有匹配的组件。", L"No matching components."), 13.f, 400, el::Tk::kColorTextSecondary);
        return;
      }

      renderComponentRowsSection(ctrl, p, pal, "tools", ctrl->tr(L"工具", L"Tools"), tools_raw, tools_shown, cur_route, route);
      renderComponentRowsSection(ctrl, p, pal, "commands", ctrl->tr(L"命令", L"Commands"), cmds_raw, cmds_shown, cur_route, route);
      renderComponentRowsSection(ctrl, p, pal, "skills", ctrl->tr(L"技能", L"Skills"), skills_raw, skills_shown, cur_route, route);
      renderComponentRowsSection(ctrl, p, pal, "hooks_services", ctrl->tr(L"钩子与服务", L"Hooks & Services"), hooks_raw, hooks_shown, cur_route, route);
    });
  });
}

// 详情页带行高/等宽选项的文本原语（标题 22/30、描述 14/24、rail 信息 12/20）
void renderDetailTextView(std::wstring_view text, float size, float line_h, int weight, el::TokenId color_tok,
                          el::Modifier mod = {}, bool mono = false, bool selectable = false) {
  const el::TokenId ftok = mono ? el::Tk::kFontMono : el::Tk::kFontBase;
  el::FontSpec f = el::Tok::font(ftok);
  f.size = size; f.weight = weight; f.lineHeight = line_h;
  el::ui::TextProps tp{text, ftok, color_tok};
  tp.fontSpec = &f; tp.selectable = selectable;
  el::ui::Text(tp, std::move(mod));
}

// 详情页「设置 / 概述」分段标签（高 38、14px、选中 500 主色 + 2px 底边）
void renderPluginDetailTab(std::wstring_view label, bool selected, std::function<void()> on_select,
                           const DshPalette& pal) {
  el::ui::Box(
      el::Mod().fixedHeight(38.f).cursorShape(el::CursorShape::Hand),
      el::ui::makeClickHandler(std::move(on_select)),
      [&]() {
        el::ui::Column(el::Mod().fillMaxHeight().alignItems(el::Align::Center), [&]() {
          el::ui::Box(
              el::Mod().growWeight(1.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
              [&]() {
                renderDetailTextView(label, 14.f, 20.f, selected ? 500 : 400,
                                     selected ? el::Tk::kColorTextPrimary : el::Tk::kColorTextSecondary);
              });
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(2.f).background(selected ? pal.text_primary : el::Color(0u)));
        });
      });
}

// 版本信息 rail 条目：标签在上、值在下
void renderPluginRailFact(std::wstring_view label, std::wstring_view value, bool mono) {
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
    renderDetailTextView(label, 12.f, 20.f, 400, el::Tk::kColorTextSecondary);
    renderDetailTextView(value, 12.f, 20.f, 400, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth(), mono, true);
  });
}

// 保活面板：子树始终挂载，仅切换可见性；隐藏态置零尺寸并裁剪 + inert，既不占布局也保留表单草稿
void renderDetailKeepAlivePanel(bool visible, el::Modifier visible_mod, el::Slot content) {
  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Box;
  spec.layout = el::LayoutKind::Stack;
  spec.hitTestable = visible;
  spec.inert = !visible;
  el::Modifier mod = visible ? std::move(visible_mod)
                             : el::Mod().fixedWidth(0.f).fixedHeight(0.f).clipContent().opacity(0.f);
  el::Emit(spec, std::move(mod), std::move(content));
}

// 替换本地化文案中的 {key} 占位符（如回滚目标版本）
std::wstring replaceDetailPlaceholder(std::wstring_view tmpl, std::wstring_view key, std::wstring_view val) {
  std::wstring out(tmpl);
  if (const size_t pos = out.find(key); pos != std::wstring::npos) out.replace(pos, key.size(), val);
  return out;
}


}  // namespace

std::wstring formatPluginVersionBadge(std::string_view ver) {
  if (ver.empty()) return {};
  return (ver.front() == 'v' || ver.front() == 'V') ? utf::utf8ToWide(ver) : (L"v" + utf::utf8ToWide(ver));
}

void renderPluginDetailText(std::wstring_view text, float size, int weight, el::TokenId color_tok,
                            el::Modifier mod, bool mono, bool one_line, bool selectable) {
  renderPluginFormText(text, size, weight, color_tok, std::move(mod), mono, one_line, selectable);
}

void emitPluginDetailBtn(std::wstring_view label, std::function<void()> on_click,
                         el::ui::ButtonType type, el::ControlSize sz, bool disabled) {
  el::ui::ButtonProps b;
  b.label = label; b.type = type; b.size = sz; b.disabled = disabled; b.onClick = std::move(on_click);
  el::ui::Button(b);
}

void renderPluginDetailSectionTitle(std::wstring_view title, std::wstring_view right_text) {
  el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(10.f), [&]() {
    renderPluginDetailText(title, 14.f, 500, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f));
    if (!right_text.empty()) renderPluginDetailText(right_text, 12.f, 400, el::Tk::kColorTextSecondary);
  });
}

void renderPluginFactRow(std::wstring_view label, std::wstring_view value, bool mono,
                         const DshPalette& pal, bool show_divider) {
  el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
    el::ui::Row(el::Mod().fillMaxWidth().padding(2.f, 11.f).gapSize(16.f).alignItems(el::Align::Center), [&]() {
      renderPluginDetailText(label, 13.f, 400, el::Tk::kColorTextSecondary, el::Mod().growWeight(1.f));
      if (mono) {
        el::ui::Box(el::Mod().background(pal.bg_module_platform).radius(4.f).padding(6.f, 2.f), [&]() {
          renderPluginDetailText(value, 12.f, 400, el::Tk::kColorTextPrimary, {}, true, false, true);
        });
      } else {
        renderPluginDetailText(value, 13.f, 400, el::Tk::kColorTextPrimary, {}, false, false, true);
      }
    });
    if (show_divider) el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
  });
}

void renderPluginBreadcrumbBar(std::wstring_view crumb_text, const DshPalette& pal, std::function<void()> on_back) {
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod().padding(6.f, 4.f).gapSize(4.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
      el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
      [on_back = std::move(on_back)](el::Event& ev) {
        if (ev.type == el::EventType::PointerDown && ev.button == 0) { if (on_back) on_back(); return true; }
        return false;
      },
      [&]() {
        renderDshIcon(DshIcon::ChevronLeft, 14.f, pal.text_secondary);
        renderPluginDetailText(crumb_text, 13.f, 400, el::Tk::kColorTextSecondary);
      });
}

void renderPluginMarkdownDetailCard(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal,
                                    std::string_view markdown_u8, bool show_heading) {
  if (markdown_u8.empty()) return;
  const std::wstring md_w = utf::utf8ToWide(markdown_u8);
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
    if (show_heading) renderPluginDetailSectionTitle(ctrl->tr(L"详细介绍", L"Details"));
    el::ui::Box(
        el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 1.f).radius(12.f).padding(18.f, 16.f),
        [&]() {
          el::ui::MarkdownProps mp;
          mp.markdown = md_w; mp.enableGfm = true; mp.selectable = true; mp.fontSize = 13.5f;
          mp.locale = ctrl->isEnglish() ? &el::ui::markdownLocaleEnUS() : &el::ui::markdownLocaleZhCN();
          mp.onLinkClick = [ctrl](std::wstring_view url) { ctrl->openChatLink(url); };
          el::ui::Markdown(mp, el::Mod().fillMaxWidth());
        });
  });
}

void renderPluginDetailPage(const std::shared_ptr<AppController>& ctrl, const plugin::PluginRuntimeInfo& p,
                            const DshPalette& pal, el::State<PluginViewRoute> route,
                            el::State<std::string> active_tab, el::State<std::string> confirm_uninstall_id) {
  // 存活守卫：未安装的官方连接器不允许停留在已安装详情页，立即安全返回列表
  if (p.manifest.official_connector && !p.installed) {
    active_tab.set(resolveSafeReturnTab(ctrl, route.peek().return_tab));
    route.set({PluginViewRoute::Kind::List, {}, false, {}, {}});
    return;
  }

  el::ui::Key(pluginFormKeyHash("pkg_detail:" + p.manifest.id), [&]() {
    const bool en = ctrl->isEnglish();
    const std::wstring title = translateUtf8Pair(p.manifest.name_zh, p.manifest.name_en);
    const std::wstring desc = translateUtf8Pair(p.manifest.desc_zh, p.manifest.desc_en);
    const PluginViewRoute cur = route.get();
    const std::string safe_tab = cur.return_tab.empty() ? std::string{} : resolveSafeReturnTab(ctrl, cur.return_tab);
    const std::wstring_view crumb_text =
        (safe_tab == "connectors") ? ctrl->tr(L"连接器", L"Connectors")
        : (safe_tab == "discover" ? ctrl->tr(L"发现", L"Discover")
           : (cur.from_more ? ctrl->tr(L"实验性插件", L"Experimental plugins") : ctrl->tr(L"插件", L"Plugins")));

    const auto conn = ctrl->connectorsController();
    const bool is_official_connector = p.manifest.official_connector;
    const bool is_builtin_config = isBuiltinPluginConfigView(p);
    const bool show_enable_toggle = is_official_connector || p.manifest.experimental || p.manifest.on_demand_official ||
                                    !p.manifest.default_enabled || p.manifest.user_toggleable ||
                                    p.manifest.source == plugin::PluginSource::Bundle;
    const bool can_uninstall = is_official_connector || p.manifest.source == plugin::PluginSource::Bundle;
    const bool direct_uninstall = is_official_connector;
    const bool more_uninstall = can_uninstall && !direct_uninstall;
    const bool connector_busy = is_official_connector && conn && conn->isOfficialConnectorBusy(p.manifest.id);
    const bool package_busy = ctrl->isExternalPluginInstalling();
    const bool action_busy = connector_busy || package_busy;
    const std::optional<plugin::ConnectorAccountEntry> connector_account =
        (is_official_connector && p.enabled_intent && conn) ? conn->findAccountForPlugin(p.manifest.id) : std::nullopt;

    const std::string detail_u8 = utf::wideToUtf8(
        translateUtf8Pair(p.manifest.detail_zh, p.manifest.detail_en));
    const bool has_overview = !detail_u8.empty();
    const bool has_custom_card = (p.manifest.id == "subagent" || p.manifest.id == "web-search" ||
                                  p.manifest.id == "cot-translation" || p.manifest.id == "computer-use" ||
                                  p.manifest.id == "timeline" || p.manifest.id == "voice-input" ||
                                  p.manifest.id == "read-aloud" || p.manifest.id == "auto-review");
    const bool has_config = !is_official_connector && (has_custom_card || !p.manifest.config_schema.empty());
    const bool has_preview = hasConnectorPreviewImage(p.manifest.id);

    // 当前内容列宽：页面窄屏单栏时不扣侧栏宽，边距收为 20px；宽布局下 hero 与主栏/rail 自适应
    const bool page_compact = (el::currentWindow() ? el::currentWindow()->size().w : 1440.f) < 768.f;
    const float right_pane_w = std::max(
        1.f, resolveCenterPaneWidth(ctrl) - (page_compact ? 0.f : ctrl->pluginWorkspaceSidebarWidth()) - 0.5f);
    const float hpad = (page_compact || right_pane_w < 560.f) ? 20.f : kPluginWorkspaceDetailPaddingX;
    const float content_w = std::min(kPluginWorkspaceContentMaxWidth, std::max(120.f, right_pane_w - 2.f * hpad));

    auto detail_tab = el::ui::UseState(std::string("settings"));
    auto detail_info = el::ui::UseState(false);
    const std::string tab_key = detail_tab.get();
    // 上游在详情宽度 <= 740px 时把版本信息 rail 收进第三个「版本信息」标签页
    const bool compact_detail = content_w <= 740.f;
    auto last_detail_compact = el::ui::UseState(false);
    if (last_detail_compact.peek() != compact_detail) {
      last_detail_compact.mutate() = compact_detail;
      // 恢复宽布局时退出信息标签页，缩窄后回到之前的设置/概述选择
      if (!compact_detail && detail_info.peek()) detail_info.mutate() = false;
    }
    const bool show_tabs = !is_builtin_config;
    const bool info_active = show_tabs && compact_detail && detail_info.get();
    const bool overview_active = show_tabs && !info_active && tab_key == "overview" && has_overview;
    auto selectDetailTab = [detail_tab, detail_info](std::string key) mutable {
      if (key == "information") {
        detail_info.set(true);
        return;
      }
      detail_tab.set(std::move(key));
      detail_info.set(false);
    };

    // 普通可移除 bundle 的卸载收进「更多」菜单；官方连接器保持直接卸载入口
    auto requestUninstall = [confirm_uninstall_id, pid = p.manifest.id]() { confirm_uninstall_id.set(pid); };
    auto renderMoreMenu = [&]() {
      auto menu_open = el::ui::UseState(false);
      el::ui::PopoverProps mp;
      mp.placement = el::Placement::BelowEnd;
      mp.trigger = el::ui::PopoverTrigger::Click;
      mp.onOpenChange = [menu_open](bool v) mutable { menu_open.set(v); };
      mp.showArrow = false;
      mp.autoClose = true;
      mp.menuSurface = true;
      mp.width = 148.f;
      mp.anchorMargin = 4.f;
      mp.paddingX = 4.f;
      mp.paddingY = 4.f;
      mp.radius = 10.f;
      mp.disabled = action_busy;
      el::ui::Popover(
          mp,
          [&]() {
            renderDshTooltip(ctrl->tr(L"更多", L"More"), el::Placement::AboveEnd, [&]() {
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().fixedWidth(36.f).fixedHeight(36.f).alignItems(el::Align::Center)
                      .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand)
                      .opacity(action_busy ? 0.45f : 1.f),
                  el::Color(0u), pal.bg_hover, 9.f, pal.border_card, 0.5f, el::EventFn{},
                  [&]() { renderDshIcon(DshIcon::MoreHorizontal, 16.f, pal.text_secondary); });
            }, {}, 300);
          },
          [&]() {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().fillMaxWidth().padding(8.f, 6.f).gapSize(8.f).alignItems(el::Align::Center)
                      .cursorShape(el::CursorShape::Hand),
                  el::Color(0u), pal.hover_danger, 6.f, el::Color(0u), 0.f,
                  el::ui::makeClickHandler([menu_open, requestUninstall]() mutable {
                    menu_open.set(false);
                    requestUninstall();
                  }),
                  [&]() {
                    renderDshIcon(DshIcon::Trash, 14.f, pal.danger);
                    renderDetailTextView(ctrl->tr(L"卸载", L"Uninstall"), 12.5f, 20.f, 400, el::Tk::kColorDanger);
                  });
            });
          });
    };

    auto renderActions = [&]() {
      if (!can_uninstall && !show_enable_toggle) return;
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f).alignItems(el::Align::Center), [&]() {
        // 详情启停改为带文字按钮；plugins.detail.toggle 槽位有贡献时在操作行内交给它接管
        if (show_enable_toggle) {
          if (ctrl->uiPluginHost().seatHasEntries("plugins.detail.toggle")) {
            el::ui::Row(el::Mod().fixedHeight(36.f), [&]() {
              ctrl->uiPluginHost().renderSeat(pal, "plugins.detail.toggle", 36.f, 132.f);
            });
          } else {
            const bool enabled = p.enabled_intent;
            el::ui::Key(pluginFormKeyHash("detail:enable_btn"), [&, enabled]() {
              emitPluginDetailBtn(
                  enabled ? ctrl->tr(L"停用插件", L"Disable") : ctrl->tr(L"启用插件", L"Enable"),
                  [ctrl, conn, is_official_connector, pid = p.manifest.id, enabled]() {
                    const bool next_on = !enabled;
                    if (is_official_connector) {
                      if (conn) conn->setOfficialConnectorEnabledAsync(pid, next_on, true);
                    } else {
                      ctrl->setPluginEnabledUi(pid, next_on);
                    }
                  },
                  enabled ? el::ui::ButtonType::Default : el::ui::ButtonType::Primary,
                  el::ControlSize::Md, action_busy);
            });
          }
        }
        if (direct_uninstall) {
          el::ui::Key(pluginFormKeyHash("detail:uninstall_btn"), [&]() {
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod().fixedHeight(36.f).padding(12.f, 0.f).gapSize(6.f).opacity(action_busy ? 0.45f : 1.f)
                    .alignItems(el::Align::Center)
                    .cursorShape(action_busy ? el::CursorShape::NotAllowed : el::CursorShape::Hand),
                el::Color(0u), action_busy ? el::Color(0u) : pal.hover_danger, 9.f, pal.danger.withAlpha(0.55f), 0.5f,
                action_busy ? el::EventFn{} : el::EventFn([requestUninstall](el::Event& ev) mutable {
                  if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                    requestUninstall(); ev.stop(); return true;
                  }
                  return false;
                }),
                [&]() {
                  renderDshIcon(DshIcon::Trash, 13.f, pal.danger);
                  renderDetailTextView(ctrl->tr(L"卸载", L"Uninstall"), 13.f, 20.f, 500, el::Tk::kColorDanger);
                },
                el::Color(0u), false, action_busy);
          });
        }
        if (more_uninstall) renderMoreMenu();
      });
    };

    auto renderIdentityBody = [&]() {
      el::ui::Box(el::Mod().fixedWidth(48.f).fixedHeight(48.f).background(pal.bg_elevated).radius(12.f), [&]() {
        renderPluginArtworkTile(p.manifest.id, p.manifest.icon, pal, 48.f, 36.f, 12.f);
      });
      el::ui::Row(el::Mod().fillMaxWidth().padding(0.f, 6.f, 0.f, 0.f).gapSize(8.f).alignItems(el::Align::Center)
                      .wrapItems(true),
                  [&]() {
        renderDetailTextView(title, 22.f, 30.f, 500, el::Tk::kColorTextPrimary);
        if (!is_builtin_config) {
          if (const std::wstring vt = formatPluginVersionBadge(p.manifest.version); !vt.empty()) {
            renderPluginStatusTag(vt, PluginTagTone::Neutral, pal);
          }
          if (p.manifest.experimental) renderPluginStatusTag(ctrl->tr(L"实验性", L"Experimental"), PluginTagTone::Info, pal);
          if (connector_account.has_value()) renderConnectorAccountBadge(*connector_account, en, pal);
        }
        if (p.state == plugin::PluginState::Failed) renderPluginStatusTag(ctrl->tr(L"异常", L"Problem"), PluginTagTone::Danger, pal);
        else if (p.state == plugin::PluginState::BlockedByDependency) renderPluginStatusTag(ctrl->tr(L"未运行", L"Not running"), PluginTagTone::Danger, pal);
      });
      if (!desc.empty()) {
        renderDetailTextView(desc, 14.f, 24.f, 400, el::Tk::kColorTextSecondary,
                             el::Mod().fillMaxWidth().padding(0.f, 2.f, 0.f, 6.f));
      }
      if (!p.last_error.empty()) {
        el::ui::Row(el::Mod().fillMaxWidth().background(pal.hover_danger).radius(8.f).padding(12.f, 8.f)
                        .gapSize(10.f).alignItems(el::Align::Center), [&]() {
          renderDetailTextView(std::wstring(ctrl->tr(L"原因：", L"Reason: ")) + utf::utf8ToWide(p.last_error),
                               12.f, 18.f, 400, el::Tk::kColorDanger, el::Mod().growWeight(1.f), true);
          if (p.state == plugin::PluginState::Failed && p.manifest.source == plugin::PluginSource::Bundle) {
            emitPluginDetailBtn(ctrl->tr(L"重启插件", L"Restart"), [ctrl, pid = p.manifest.id]() { ctrl->restartPluginUi(pid); },
                                el::ui::ButtonType::Primary, el::ControlSize::Sm);
          }
        });
      }
      renderActions();
    };

    auto renderPreview = [&]() {
      if (!has_preview) return;
      el::ui::Key(pluginFormKeyHash("detail:preview_banner"), [&]() {
        renderConnectorPreviewImage(p.manifest.id, en, pal, 0.f);
      });
    };

    auto renderConfig = [&]() {
      if (!has_config) return;
      el::ui::Key(pluginFormKeyHash("detail:config_card"), [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
          if (!is_builtin_config) renderPluginDetailSectionTitle(ctrl->tr(L"配置", L"Configuration"));
          if (!renderBuiltinPluginCustomConfigCard(ctrl, p, pal)) renderStagedPluginSchemaForm(ctrl, p, pal);
        });
      });
    };

    el::ui::Column(el::Mod().fillMaxWidth().gapSize(28.f), [&]() {
      renderPluginBreadcrumbBar(crumb_text, pal, [ctrl, route, active_tab, cur]() mutable {
        if (!cur.return_tab.empty()) {
          active_tab.set(resolveSafeReturnTab(ctrl, cur.return_tab));
          route.set({PluginViewRoute::Kind::List, {}, false, {}, {}});
        } else {
          route.set({cur.from_more ? PluginViewRoute::Kind::More : PluginViewRoute::Kind::List, {}, false, {}, {}});
        }
      });

      // 1) hero：左侧身份（图标/标题/描述/操作）+ 右侧 16:9 预览；窄宽时上下堆叠
      if (has_preview && content_w > 740.f) {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(64.f).alignItems(el::Align::Start), [&]() {
          el::ui::Column(el::Mod().growWeight(0.9f), [&]() { renderIdentityBody(); });
          el::ui::Column(el::Mod().growWeight(1.6f), [&]() { renderPreview(); });
        });
      } else if (has_preview) {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(24.f), [&]() {
          el::ui::Column(el::Mod().fillMaxWidth(), [&]() { renderIdentityBody(); });
          renderPreview();
        });
      } else {
        el::ui::Column(el::Mod().fillMaxWidth(), [&]() { renderIdentityBody(); });
      }

      // 2) 分段标签：设置（配置/组件）与概述（Markdown 详细介绍）
      if (show_tabs) {
        el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(28.f).alignItems(el::Align::Center), [&]() {
            renderPluginDetailTab(ctrl->tr(L"设置", L"Settings"), !info_active && tab_key == "settings",
                                  [selectDetailTab]() mutable { selectDetailTab("settings"); }, pal);
            if (has_overview) {
              renderPluginDetailTab(ctrl->tr(L"概述", L"Overview"), !info_active && tab_key == "overview",
                                    [selectDetailTab]() mutable { selectDetailTab("overview"); }, pal);
            }
            if (compact_detail) {
              renderPluginDetailTab(ctrl->tr(L"版本信息", L"Version information"), info_active,
                                    [selectDetailTab]() mutable { selectDetailTab("information"); }, pal);
            }
          });
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_card));
        });
      }

      // 3) 内置插件配置页保持单页：详细介绍（如有）→ 配置 → 辅助模型 → 座位，不展示组件与版本 rail
      if (is_builtin_config) {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(24.f), [&]() {
          if (has_overview) {
            el::ui::Key(pluginFormKeyHash("detail:markdown"), [&]() {
              renderPluginMarkdownDetailCard(ctrl, pal, detail_u8, false);
            });
          }
          renderConfig();
          renderPluginAuxiliarySection(ctrl, p, pal);
          ctrl->uiPluginHost().renderSeat(
              pal,
              "plugins.detail.actions,plugins.detail.badge,plugins.detail.section,plugins.row.config,plugins.section.detail,plugins.bundle.activation,plugins.bundle.config,plugins.bundle.settings",
              32.f);
        });
        return;
      }

      auto renderSettingsBody = [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(24.f), [&]() {
          renderConfig();
          if (connector_account.has_value()) {
            el::ui::Key(pluginFormKeyHash("detail:connector_account"), [&]() {
              renderConnectorAccountSection(ctrl, conn, *connector_account, pal);
            });
          }
          renderPluginAuxiliarySection(ctrl, p, pal);
          ctrl->uiPluginHost().renderSeat(
              pal,
              "plugins.detail.actions,plugins.detail.badge,plugins.detail.section,plugins.row.config,plugins.section.detail,plugins.bundle.activation,plugins.bundle.config,plugins.bundle.settings",
              32.f);
          renderPluginComponentsArea(ctrl, p, pal, cur, route);
        });
      };

      auto renderRail = [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(20.f), [&]() {
          renderDetailTextView(ctrl->tr(L"版本信息", L"Version information"), 14.f, 20.f, 500,
                               el::Tk::kColorTextPrimary);
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(20.f), [&]() {
            if (!p.manifest.version.empty()) {
              renderPluginRailFact(ctrl->tr(L"当前版本", L"Version"), utf::utf8ToWide(p.manifest.version), false);
            }
            const std::wstring src_val = (p.manifest.source == plugin::PluginSource::Builtin)
                                             ? std::wstring(ctrl->tr(L"内置", L"Built-in")) : p.bundle_dir.wstring();
            renderPluginRailFact(ctrl->tr(L"代码来源", L"Source"), src_val,
                                 p.manifest.source == plugin::PluginSource::Bundle);
            const std::string& pkg_id = !p.manifest.package_name.empty() ? p.manifest.package_name : p.manifest.id;
            renderPluginRailFact(ctrl->tr(L"包名", L"Package name"), utf::utf8ToWide(pkg_id), true);
          });
          // 版本 rail 内的本地包操作（npm registry 检查在 DSH-N 不存在）：安装包升级与回滚
          const bool can_update = !is_official_connector && p.manifest.source == plugin::PluginSource::Bundle;
          if (can_update || !p.last_good_version.empty()) {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
              if (can_update) {
                emitPluginDetailBtn(
                    ctrl->tr(L"从安装包更新…", L"Update from package…"),
                    [ctrl]() {
                      if (const std::wstring path = ctrl->pickPackageFileForPluginInstall(); !path.empty()) {
                        ctrl->updatePluginFromPathAsync(std::filesystem::path(path));
                      }
                    },
                    el::ui::ButtonType::Default, el::ControlSize::Sm, action_busy);
              }
              if (!p.last_good_version.empty()) {
                const std::wstring rollback_label = replaceDetailPlaceholder(
                    ctrl->tr(L"回滚到 {version}", L"Roll back to {version}"), L"{version}",
                    formatPluginVersionBadge(p.last_good_version));
                emitPluginDetailBtn(
                    rollback_label,
                    [ctrl, pid = p.manifest.id]() { ctrl->rollbackPluginAsync(pid); },
                    el::ui::ButtonType::Default, el::ControlSize::Sm, action_busy);
              }
            });
          }
        });
      };

      // 4) 内容两栏：主栏（设置/概述）与 260px 版本信息 rail；窄宽时三面板经标签切换
      // 设置、概述、版本信息始终挂载，仅切换可见性，避免切标签丢失未保存的表单草稿
      auto renderMainPanel = [&]() {
        renderDetailKeepAlivePanel(!info_active && !overview_active, el::Mod().fillMaxWidth(), renderSettingsBody);
        if (has_overview) {
          renderDetailKeepAlivePanel(overview_active, el::Mod().fillMaxWidth(), [&]() {
            el::ui::Key(pluginFormKeyHash("detail:markdown"), [&]() {
              renderPluginMarkdownDetailCard(ctrl, pal, detail_u8, false);
            });
          });
        }
      };
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(compact_detail ? 0.f : 64.f).alignItems(el::Align::Start), [&]() {
        renderDetailKeepAlivePanel(!info_active, el::Mod().growWeight(1.f), renderMainPanel);
        renderDetailKeepAlivePanel(!compact_detail || info_active,
                                   compact_detail ? el::Mod().growWeight(1.f) : el::Mod().fixedWidth(260.f),
                                   renderRail);
      });
    });
  });
}

void renderPluginRowDetailPage(const std::shared_ptr<AppController>& ctrl, const plugin::PluginRuntimeInfo& p,
                               std::string_view row_id, const DshPalette& pal,
                               el::State<PluginViewRoute> route, el::State<std::string> active_tab) {
  (void)active_tab;
  const PluginViewRoute cur = route.get();
  const plugin::PluginComponentInfo* target = nullptr;
  for (const auto& c : p.components) {
    if (c.id == row_id) { target = &c; break; }
  }
  if (!target) {
    route.set({PluginViewRoute::Kind::PackageDetail, p.manifest.id, cur.from_more, cur.return_tab, {}});
    return;
  }

  el::ui::Key(pluginFormKeyHash("row_detail:" + p.manifest.id + ":" + std::string(row_id)), [&]() {
    const bool en = ctrl->isEnglish();
    const std::wstring plugin_title = translateUtf8Pair(p.manifest.name_zh, p.manifest.name_en);
    const std::wstring row_title = resolveComponentDisplayTitle(p.manifest.id, target->id);
    const std::string& desc_u8 = en ? target->detail : (target->detail_zh.empty() ? target->detail : target->detail_zh);
    const bool plugin_active = (p.state == plugin::PluginState::Active);
    const bool comp_running = target->toggleable ? (plugin_active && target->enabled) : plugin_active;

    el::ui::Column(el::Mod().fillMaxWidth().gapSize(28.f), [&]() {
      // 面包屑（< 插件名称）与子组件头信息
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(20.f), [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center), [&]() {
          renderPluginBreadcrumbBar(plugin_title, pal, [route, pid = p.manifest.id, cur]() mutable {
            route.set({PluginViewRoute::Kind::PackageDetail, pid, cur.from_more, cur.return_tab, {}});
          });
        });
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(14.f).alignItems(el::Align::Center), [&]() {
          renderPluginArtworkTile("__component_row__", {}, pal, 48.f, 36.f, 16.f);
          el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
            el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center).wrapItems(true), [&]() {
              renderPluginDetailText(row_title, 20.f, 500, el::Tk::kColorTextPrimary);
              renderPluginStatusTag(comp_running ? ctrl->tr(L"运行中", L"Active") : ctrl->tr(L"未运行", L"Not running"),
                                    comp_running ? PluginTagTone::Success : PluginTagTone::Neutral, pal);
            });
            renderPluginDetailText(utf::utf8ToWide(target->id), 12.f, 400, el::Tk::kColorTextPlaceholder, {}, true, false, true);
          });
        });
        if (!desc_u8.empty()) {
          renderPluginDetailText(utf::utf8ToWide(desc_u8), 13.5f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
        }
      });

      // 子组件专属配置视图分发
      if (p.manifest.id == "forge" && (row_id == "forge-github" || row_id == "forge-gitlab")) {
        renderForgeHostConfigView(ctrl, p, row_id, pal);
      } else {
        renderNoticeBanner(pal, ctrl->tr(L"该组件暂无可配置项。", L"This component has no configurable settings."));
      }
    });
  });
}

}  // namespace dsh::ui
