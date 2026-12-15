#include "ui/views/plugins/plugins_views.h"

#include "base/utf.h"
#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/state/connectors_controller.h"
#include "ui/views/plugins/connector_account_view.h"
#include "ui/views/plugins/connector_preview_image.h"
#include "ui/widgets/form_controls.h"

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <filesystem>
#include <string>
#include <vector>

namespace dsh::ui {
namespace {

constexpr uint64_t fnv1a64(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

std::string trimAscii(std::string_view sv) {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
  return std::string(sv);
}

std::wstring trimWide(std::wstring_view sv) {
  while (!sv.empty() && std::iswspace(sv.front())) sv.remove_prefix(1);
  while (!sv.empty() && std::iswspace(sv.back())) sv.remove_suffix(1);
  return std::wstring(sv);
}

std::wstring formatVersionBadge(std::string_view ver) {
  if (ver.empty()) return {};
  return (ver.front() == 'v' || ver.front() == 'V') ? utf::utf8ToWide(ver) : (L"v" + utf::utf8ToWide(ver));
}

bool isDshnPathW(std::wstring_view w) {
  if (w.size() < 5) return false;
  std::wstring ext(w.substr(w.size() - 5));
  for (wchar_t& c : ext) c = static_cast<wchar_t>(std::towlower(c));
  return ext == L".dshn";
}

void renderDetailText(std::wstring_view text, float size, int weight, el::TokenId color_tok,
                      el::Modifier mod = {}, bool mono = false, bool one_line = false, bool selectable = false) {
  const el::TokenId ftok = mono ? el::Tk::kFontMono : el::Tk::kFontBase;
  el::FontSpec f = el::Tok::font(ftok);
  f.size = size;
  f.weight = weight;
  f.lineHeight = 0.f;
  el::ui::TextProps tp{text, ftok, color_tok};
  tp.fontSpec = &f;
  tp.selectable = selectable;
  if (one_line) { tp.maxLines = 1; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

void emitDetailBtn(std::wstring_view label, std::function<void()> on_click,
                   el::ui::ButtonType type = el::ui::ButtonType::Default,
                   el::ControlSize sz = el::ControlSize::Md, bool disabled = false) {
  el::ui::ButtonProps b;
  b.label = label;
  b.type = type;
  b.size = sz;
  b.disabled = disabled;
  b.onClick = std::move(on_click);
  el::ui::Button(b);
}

void renderDetailSectionTitle(std::wstring_view title, std::wstring_view count_text = {}) {
  el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(10.f), [&]() {
    renderDetailText(title, 14.f, 500, el::Tk::kColorTextPrimary);
    if (!count_text.empty()) renderDetailText(count_text, 12.f, 400, el::Tk::kColorTextSecondary);
  });
}

// 原版 .facts 行：无外框，左右两端对齐，底部 1px 发丝分割线
void renderFactRow(std::wstring_view label, std::wstring_view value, bool mono,
                   const DshPalette& pal, bool show_divider = true) {
  el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
    el::ui::Row(el::Mod().fillMaxWidth().padding(2.f, 11.f).gapSize(16.f).alignItems(el::Align::Center), [&]() {
      renderDetailText(label, 13.f, 400, el::Tk::kColorTextSecondary, el::Mod().growWeight(1.f));
      if (mono) {
        el::ui::Box(el::Mod().background(pal.bg_module_platform).radius(4.f).padding(6.f, 2.f), [&]() {
          renderDetailText(value, 12.f, 400, el::Tk::kColorTextPrimary, {}, true, false, true);
        });
      } else {
        renderDetailText(value, 13.f, 400, el::Tk::kColorTextPrimary, {}, false, false, true);
      }
    });
    if (show_divider) el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
  });
}

void renderBreadcrumbBar(std::wstring_view crumb_text, const DshPalette& pal, std::function<void()> on_back) {
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod().padding(6.f, 4.f).gapSize(4.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
      el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
      [on_back = std::move(on_back)](el::Event& ev) {
        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
          if (on_back) on_back();
          return true;
        }
        return false;
      },
      [&]() {
        renderDshIcon(DshIcon::ChevronLeft, 14.f, pal.text_secondary);
        renderDetailText(crumb_text, 13.f, 400, el::Tk::kColorTextSecondary);
      });
}

void renderMarkdownDetailCard(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              std::string_view markdown_u8,
                              bool show_heading) {
  if (markdown_u8.empty()) return;
  const std::wstring md_w = utf::utf8ToWide(markdown_u8);
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
    if (show_heading) renderDetailSectionTitle(ctrl->tr(L"详细介绍", L"Details"));
    el::ui::Box(
        el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 1.f).radius(12.f).padding(18.f, 16.f),
        [&]() {
          el::ui::MarkdownProps mp;
          mp.markdown = md_w;
          mp.enableGfm = true;
          mp.selectable = true;
          mp.fontSize = 13.5f;
          mp.locale = ctrl->isEnglish() ? &el::ui::markdownLocaleEnUS() : &el::ui::markdownLocaleZhCN();
          mp.onLinkClick = [ctrl](std::wstring_view url) { ctrl->openChatLink(url); };
          el::ui::Markdown(mp, el::Mod().fillMaxWidth());
        });
  });
}

// 切换插件内单个组件的启用状态并持久化 __disabled_components 列表
void togglePluginComponent(const std::shared_ptr<AppController>& ctrl,
                           const std::string& pid,
                           const nlohmann::json& user_cfg,
                           const std::string& comp_key,
                           bool next_on) {
  std::vector<std::string> next_arr;
  if (user_cfg.is_object() && user_cfg.contains("__disabled_components") &&
      user_cfg["__disabled_components"].is_array()) {
    for (const auto& item : user_cfg["__disabled_components"]) {
      if (!item.is_string()) continue;
      const std::string& k = item.get_ref<const std::string&>();
      if (!k.empty() && k != comp_key && std::find(next_arr.begin(), next_arr.end(), k) == next_arr.end()) {
        next_arr.push_back(k);
      }
    }
  }
  if (!next_on) next_arr.push_back(comp_key);
  ctrl->savePluginConfig(pid, nlohmann::json{{"__disabled_components", next_arr}});
}

// 按类别聚合的组件 RowsSection（工具 / 命令 / 技能 / 钩子与服务），超过 10 项时在组内提供搜索框
void renderComponentRowsSection(const std::shared_ptr<AppController>& ctrl,
                                const plugin::PluginRuntimeInfo& p,
                                const DshPalette& pal,
                                std::string_view group_key,
                                std::wstring_view group_title,
                                const std::vector<const plugin::PluginComponentInfo*>& items) {
  if (items.empty()) return;
  const bool en = ctrl->isEnglish();
  const bool plugin_active = (p.state == plugin::PluginState::Active);

  el::ui::Key(fnv1a64("detail:rows_group:" + std::string(group_key)), [&]() {
    auto grp_filter = el::ui::UseState(std::wstring{});
    const bool show_search = items.size() > 10;

    el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
      el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(10.f), [&]() {
        el::ui::Box(el::Mod().growWeight(1.f), [&]() {
          renderDetailSectionTitle(group_title, std::to_wstring(items.size()));
        });
        if (show_search) {
          el::ui::Key(fnv1a64("detail:group_filter:" + std::string(group_key)), [&]() {
            el::ui::InputProps fi;
            fi.value = grp_filter.get();
            fi.placeholder = ctrl->tr(L"筛选…", L"Filter…");
            fi.clearable = true;
            fi.size = el::ControlSize::Sm;
            fi.onChange = [grp_filter](std::wstring v) mutable { grp_filter.set(std::move(v)); };
            el::ui::Input(fi, el::Mod().fixedWidth(200.f));
          });
        }
      });

      const std::wstring q = show_search ? grp_filter.get() : std::wstring{};
      std::vector<const plugin::PluginComponentInfo*> filtered;
      filtered.reserve(items.size());
      for (const auto* c : items) {
        if (!q.empty()) {
          const std::wstring cdet_zh = utf::utf8ToWide(c->detail_zh);
          if (!containsInsensitiveW(utf::utf8ToWide(c->id), q) &&
              !containsInsensitiveW(utf::utf8ToWide(c->detail), q) &&
              (cdet_zh.empty() || !containsInsensitiveW(cdet_zh, q))) {
            continue;
          }
        }
        filtered.push_back(c);
      }

      if (filtered.empty()) {
        renderDetailText(ctrl->tr(L"无匹配项", L"No matching items"), 13.f, 400, el::Tk::kColorTextSecondary);
        return;
      }

      el::ui::Column(
          el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 1.f).radius(12.f).padding(16.f, 4.f),
          [&]() {
            for (size_t idx = 0; idx < filtered.size(); ++idx) {
              const auto& comp = *filtered[idx];
              const std::wstring cid = utf::utf8ToWide(comp.id);
              const std::string& desc_u8 = en ? comp.detail : (comp.detail_zh.empty() ? comp.detail : comp.detail_zh);
              const std::wstring cdet = utf::utf8ToWide(desc_u8);
              const std::string comp_key = comp.kind + ":" + comp.id;
              const bool comp_running = comp.toggleable ? (plugin_active && comp.enabled) : plugin_active;

              el::ui::Key(fnv1a64("comp:" + comp_key), [&]() {
                el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
                  el::ui::Row(
                      el::Mod().fillMaxWidth().padding(0.f, 12.f).gapSize(14.f).alignItems(el::Align::Center)
                          .opacity((!comp.toggleable || comp.enabled) ? 1.f : 0.65f),
                      [&]() {
                        renderPluginArtworkTile("__component_row__", {}, pal, 40.f, 30.f, 8.f);
                        el::ui::Column(el::Mod().growWeight(1.f).gapSize(3.f), [&]() {
                          renderDetailText(cid, 13.5f, 500, el::Tk::kColorTextPrimary);
                          if (!cdet.empty()) {
                            renderDetailText(cdet, 12.5f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
                          }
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
                            renderDetailText(st_lbl, 12.5f, 400, el::Tk::kColorTextSecondary);
                          });

                          if (comp.toggleable) {
                            el::ui::Key(fnv1a64("comp_sw:" + comp_key), [&]() {
                              el::ui::SwitchProps csw;
                              csw.checked = comp.enabled;
                              csw.onChange = [ctrl, pid = p.manifest.id, user_cfg = p.user_config, comp_key](bool next_on) {
                                togglePluginComponent(ctrl, pid, user_cfg, comp_key, next_on);
                              };
                              el::ui::Switch(csw);
                            });
                          }
                        });
                      });
                  if (idx + 1 < filtered.size()) {
                    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
                  }
                });
              });
            }
          });
    });
  });
}

// 渲染 .dshn 安装包结构预检卡片（图标、版本、作者、平台兼容性与能力摘要）
void renderPackagePreviewCard(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              const plugin::PackagePreviewInfo& info) {
  const auto& m = info.manifest;
  const bool en = ctrl->isEnglish();
  const std::wstring pname = utf::utf8ToWide(en ? m.name_en : m.name_zh);
  const std::wstring pdesc = utf::utf8ToWide(en ? m.desc_en : m.desc_zh);
  const std::wstring plat_w = utf::utf8ToWide(plugin::currentPlatformKey());

  el::ui::Column(
      el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_card, 1.f).radius(10.f).padding(12.f).gapSize(8.f),
      [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Center), [&]() {
          renderPluginArtworkTile(m.id, m.icon, pal, 42.f, 30.f, 9.f);
          el::ui::Column(el::Mod().growWeight(1.f).gapSize(3.f), [&]() {
            el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
              renderDetailText(pname, 14.f, 600, el::Tk::kColorTextPrimary);
              if (const std::wstring vt = formatVersionBadge(m.version); !vt.empty()) {
                renderPluginStatusTag(vt, PluginTagTone::Neutral, pal);
              }
              renderPluginStatusTag(
                  (info.platform_supported ? (en ? L"Compatible: " : L"已适配 ") : (en ? L"Unsupported: " : L"不支持 ")) + plat_w,
                  info.platform_supported ? PluginTagTone::Success : PluginTagTone::Danger, pal);
            });
            std::wstring sub = utf::utf8ToWide(m.id);
            if (!m.author.empty()) sub += L" · " + utf::utf8ToWide(m.author);
            renderDetailText(sub, 11.5f, 400, el::Tk::kColorTextPlaceholder, {}, true);
          });
        });

        if (!pdesc.empty()) renderDetailText(pdesc, 12.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());

        std::wstring caps;
        auto pushCap = [&](std::wstring_view text) {
          if (text.empty()) return;
          if (!caps.empty()) caps += L"  ·  ";
          caps.append(text);
        };
        if (!m.nav_pages.empty()) pushCap(std::wstring(ctrl->tr(L"主页面", L"Pages")) + L" " + std::to_wstring(m.nav_pages.size()));
        if (!m.dock_tabs.empty()) pushCap(std::wstring(ctrl->tr(L"工作栏", L"Dock")) + L" " + std::to_wstring(m.dock_tabs.size()));
        if (m.runtime.type == "native") pushCap(ctrl->tr(L"原生 C++ 插件", L"Native binary"));
        if (info.already_installed) {
          pushCap(std::wstring(ctrl->tr(L"覆盖升级已安装版本 ", L"Upgrades installed ")) + utf::utf8ToWide(info.installed_version));
        }
        if (!caps.empty()) renderDetailText(caps, 11.5f, 400, el::Tk::kColorTextSecondary, {}, true);
      });
}

// 校验返回目标标签页当前是否依然激活，未激活时安全回退至 "installed"
std::string resolveSafeReturnTab(const std::shared_ptr<AppController>& ctrl, std::string_view tab) {
  if (tab == "connectors" && ctrl->pluginManager().isActive("connectors")) return "connectors";
  if (tab == "discover" && ctrl->pluginManager().isActive("plugin-market")) return "discover";
  return "installed";
}

}  // namespace

void renderPluginDetailPage(const std::shared_ptr<AppController>& ctrl,
                            const plugin::PluginRuntimeInfo& p,
                            const DshPalette& pal,
                            el::State<PluginViewRoute> route,
                            el::State<std::string> active_tab,
                            el::State<std::string> confirm_uninstall_id) {
  // 存活守卫：未安装的官方连接器不允许停留在已安装详情页，立即安全返回列表
  if (p.manifest.official_connector && !p.installed) {
    const PluginViewRoute cur = route.peek();
    active_tab.set(resolveSafeReturnTab(ctrl, cur.return_tab));
    route.set({PluginViewRoute::Kind::List, {}, false, {}});
    return;
  }

  el::ui::Key(fnv1a64("pkg_detail:" + p.manifest.id), [&]() {
    const bool en = ctrl->isEnglish();
    const std::wstring title = utf::utf8ToWide(en ? p.manifest.name_en : p.manifest.name_zh);
    const std::wstring desc = utf::utf8ToWide(en ? p.manifest.desc_en : p.manifest.desc_zh);
    const PluginViewRoute cur = route.get();
    const std::string safe_tab =
        cur.return_tab.empty() ? std::string{} : resolveSafeReturnTab(ctrl, cur.return_tab);
    const std::wstring_view crumb_text =
        (safe_tab == "connectors")
            ? ctrl->tr(L"连接器", L"Connectors")
            : (safe_tab == "discover"
                   ? ctrl->tr(L"发现", L"Discover")
                   : (cur.from_more ? ctrl->tr(L"实验性插件", L"Experimental plugins")
                                    : ctrl->tr(L"插件", L"Plugins")));

    const auto conn = ctrl->connectorsController();
    const bool is_official_connector = p.manifest.official_connector;
    const bool is_builtin_config = (!is_official_connector &&
                                    p.manifest.source == plugin::PluginSource::Builtin &&
                                    !p.manifest.experimental && !p.manifest.on_demand_official &&
                                    p.manifest.listed_by_default);
    const bool show_enable_switch = (is_official_connector || p.manifest.experimental ||
                                     p.manifest.on_demand_official ||
                                     !p.manifest.default_enabled ||
                                     p.manifest.source == plugin::PluginSource::Bundle);
    const bool show_uninstall_btn = (is_official_connector ||
                                     p.manifest.source == plugin::PluginSource::Bundle);
    const bool connector_busy = is_official_connector && conn && conn->isOfficialConnectorBusy(p.manifest.id);
    const bool is_enabled = p.enabled_intent;
    const std::optional<plugin::ConnectorAccountEntry> connector_account =
        (is_official_connector && is_enabled && conn)
            ? conn->findAccountForPlugin(p.manifest.id)
            : std::nullopt;

    el::ui::Column(el::Mod().fillMaxWidth().gapSize(32.f), [&]() {
      // 1) 顶部面包屑 + 图标/操作行 + 插件标题简介
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(20.f), [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(28.f), [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center), [&]() {
            renderBreadcrumbBar(crumb_text, pal, [ctrl, route, active_tab, cur]() mutable {
              if (!cur.return_tab.empty()) {
                active_tab.set(resolveSafeReturnTab(ctrl, cur.return_tab));
                route.set({PluginViewRoute::Kind::List, {}, false, {}});
              } else {
                route.set({cur.from_more ? PluginViewRoute::Kind::More : PluginViewRoute::Kind::List, {}, false, {}});
              }
            });
          });

          el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(12.f), [&]() {
            renderPluginArtworkTile(p.manifest.id, p.manifest.icon, pal, 48.f, 36.f, 16.f);
            el::ui::Box(el::Mod().growWeight(1.f));

            if (show_uninstall_btn) {
              el::ui::Key(fnv1a64("detail:uninstall_btn"), [&]() {
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fixedHeight(30.f).padding(10.f, 0.f).gapSize(5.f).opacity(connector_busy ? 0.45f : 1.f)
                        .alignItems(el::Align::Center)
                        .cursorShape(connector_busy ? el::CursorShape::NotAllowed : el::CursorShape::Hand),
                    el::Color(0u), connector_busy ? el::Color(0u) : pal.hover_danger, 8.f,
                    pal.danger.withAlpha(0.55f), 1.f,
                    connector_busy
                        ? el::EventFn{}
                        : el::EventFn([confirm_uninstall_id, pid = p.manifest.id](el::Event& ev) mutable {
                            if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                              confirm_uninstall_id.set(pid);
                              ev.stop();
                              return true;
                            }
                            return false;
                          }),
                    [&]() {
                      renderDshIcon(DshIcon::Trash, 13.f, pal.danger);
                      renderDetailText(ctrl->tr(L"卸载", L"Uninstall"), 12.5f, 500, el::Tk::kColorDanger);
                    },
                    el::Color(0u), false, connector_busy);
              });
            }

            if (show_enable_switch) {
              el::ui::Key(fnv1a64("detail:enable_sw"), [&]() {
                renderMonochromeSwitch(
                    pal, p.enabled_intent, connector_busy,
                    [ctrl, conn, is_official_connector, pid = p.manifest.id](bool next_on) {
                      if (is_official_connector) {
                        if (conn) conn->setOfficialConnectorEnabledAsync(pid, next_on, /*trigger_activation=*/true);
                      } else {
                        ctrl->setPluginEnabledUi(pid, next_on);
                      }
                    });
              });
            }
          });
        });

        el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center).wrapItems(true), [&]() {
            renderDetailText(title, 20.f, 500, el::Tk::kColorTextPrimary);
            if (!is_builtin_config) {
              if (const std::wstring ver_tag = formatVersionBadge(p.manifest.version); !ver_tag.empty()) {
                renderPluginStatusTag(ver_tag, PluginTagTone::Neutral, pal);
              }
              if (p.manifest.experimental) renderPluginStatusTag(ctrl->tr(L"实验性", L"Experimental"), PluginTagTone::Info, pal);
              if (connector_account.has_value()) {
                renderConnectorAccountBadge(*connector_account, en, pal);
              }
            }
            // 运行异常与依赖阻塞状态对内置配置项同样可见，避免故障状态被隐藏
            if (p.state == plugin::PluginState::Failed) {
              renderPluginStatusTag(ctrl->tr(L"异常", L"Problem"), PluginTagTone::Danger, pal);
            } else if (p.state == plugin::PluginState::BlockedByDependency) {
              renderPluginStatusTag(ctrl->tr(L"未运行", L"Not running"), PluginTagTone::Danger, pal);
            }
          });

          if (!is_builtin_config) {
            const std::string& pkg_id = !p.manifest.package_name.empty() ? p.manifest.package_name : p.manifest.id;
            renderDetailText(utf::utf8ToWide(pkg_id), 12.f, 400, el::Tk::kColorTextPlaceholder, {}, true, false, true);
          }

          if (!desc.empty()) {
            renderDetailText(desc, 14.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
          }

          if (!p.last_error.empty()) {
            el::ui::Row(
                el::Mod().fillMaxWidth().background(pal.hover_danger).radius(8.f).padding(12.f, 8.f).gapSize(10.f).alignItems(el::Align::Center),
                [&]() {
                  const std::wstring err_w = std::wstring(ctrl->tr(L"原因：", L"Reason: ")) + utf::utf8ToWide(p.last_error);
                  renderDetailText(err_w, 12.f, 400, el::Tk::kColorDanger, el::Mod().growWeight(1.f), true);
                  if (p.state == plugin::PluginState::Failed && p.manifest.source == plugin::PluginSource::Bundle) {
                    emitDetailBtn(ctrl->tr(L"重启插件", L"Restart"),
                                  [ctrl, pid = p.manifest.id]() { ctrl->restartPluginUi(pid); },
                                  el::ui::ButtonType::Primary, el::ControlSize::Sm);
                  }
                });
          }
        });
      });

      // 2) 自动电脑操作顶部直接展示原版 2× 预览横幅，其余插件展示 Markdown 概览与预览图
      const bool is_cua = (p.manifest.id == "computer-use");
      const std::string& detail_u8 =
          en ? (!p.manifest.detail_en.empty() ? p.manifest.detail_en : p.manifest.detail_zh)
             : (!p.manifest.detail_zh.empty() ? p.manifest.detail_zh : p.manifest.detail_en);
      if (is_cua && hasConnectorPreviewImage(p.manifest.id)) {
        el::ui::Key(fnv1a64("detail:cua_preview"), [&]() {
          renderConnectorPreviewImage(p.manifest.id, en, pal, 960.f);
        });
      } else {
        if (!detail_u8.empty()) {
          el::ui::Key(fnv1a64("detail:markdown"), [&]() {
            renderMarkdownDetailCard(ctrl, pal, detail_u8, !is_builtin_config);
          });
        }
        if (hasConnectorPreviewImage(p.manifest.id)) {
          el::ui::Key(fnv1a64("detail:connector_preview"), [&]() {
            renderConnectorPreviewImage(p.manifest.id, en, pal, 640.f);
          });
        }
      }

      // 3) 官方连接器账号管理区块（仅启用态展示，位于详述/预览图之后、组件列表之前）
      if (connector_account.has_value()) {
        el::ui::Key(fnv1a64("detail:connector_account"), [&]() {
          renderConnectorAccountSection(ctrl, conn, *connector_account, pal);
        });
      }

      // 4) 配置区：专属配置卡片或暂存式 Schema 表单（官方连接器不渲染配置表单）
      const bool has_custom_card = (p.manifest.id == "subagent" || p.manifest.id == "web-search" ||
                                    p.manifest.id == "cot-translation" || p.manifest.id == "computer-use" ||
                                    p.manifest.id == "timeline");
      if (!is_official_connector && (has_custom_card || !p.manifest.config_schema.empty())) {
        el::ui::Key(fnv1a64("detail:config_card"), [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
            if (!is_builtin_config) renderDetailSectionTitle(ctrl->tr(L"配置", L"Configuration"));
            if (!renderBuiltinPluginCustomConfigCard(ctrl, p, pal)) {
              renderStagedPluginSchemaForm(ctrl, p, pal);
            }
          });
        });
      }

      // 自动电脑操作将当前版本的简要实现说明置于详情页底部
      if (is_cua && !detail_u8.empty()) {
        el::ui::Key(fnv1a64("detail:cua_version_notes"), [&]() {
          renderMarkdownDetailCard(ctrl, pal, detail_u8, false);
        });
      }

      if (is_builtin_config) return;

      // 5) 按类别分组渲染组件 RowsSection（工具 / 命令 / 技能 / 钩子与服务）
      if (p.components.empty()) {
        el::ui::Key(fnv1a64("detail:empty_components"), [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
            renderDetailSectionTitle(ctrl->tr(L"包含的组件", L"Components"));
            renderDetailText(
                ctrl->tr(L"该插件通过后台服务或事件钩子运行，未声明独立工具组件。",
                         L"This plugin runs via background services or hooks without standalone tool components."),
                13.f, 400, el::Tk::kColorTextSecondary);
          });
        });
      } else {
        std::vector<const plugin::PluginComponentInfo*> tools_grp, cmds_grp, skills_grp, hooks_svcs_grp;
        for (const auto& c : p.components) {
          if (c.kind == "tool" || c.kind == "mcp") tools_grp.push_back(&c);
          else if (c.kind == "command") cmds_grp.push_back(&c);
          else if (c.kind == "skill") skills_grp.push_back(&c);
          else hooks_svcs_grp.push_back(&c);
        }
        renderComponentRowsSection(ctrl, p, pal, "tools", ctrl->tr(L"工具", L"Tools"), tools_grp);
        renderComponentRowsSection(ctrl, p, pal, "commands", ctrl->tr(L"命令", L"Commands"), cmds_grp);
        renderComponentRowsSection(ctrl, p, pal, "skills", ctrl->tr(L"技能", L"Skills"), skills_grp);
        renderComponentRowsSection(ctrl, p, pal, "hooks_services", ctrl->tr(L"钩子与服务", L"Hooks & Services"), hooks_svcs_grp);
      }

      // 6) 来源信息区
      el::ui::Key(fnv1a64("detail:facts"), [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
          renderDetailSectionTitle(ctrl->tr(L"来源信息", L"Source"));
          el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
            const std::wstring src_val =
                (p.manifest.source == plugin::PluginSource::Builtin)
                    ? std::wstring(ctrl->tr(L"内置", L"Built-in"))
                    : p.bundle_dir.wstring();
            const bool has_ver = !p.manifest.version.empty();
            const bool has_author = !p.manifest.author.empty();
            const bool has_deps = !p.manifest.depends_on.empty();

            renderFactRow(ctrl->tr(L"代码来源", L"Source"), src_val,
                          p.manifest.source == plugin::PluginSource::Bundle, pal, has_ver || has_author || has_deps);
            if (has_ver) renderFactRow(ctrl->tr(L"当前版本", L"Version"), utf::utf8ToWide(p.manifest.version), false, pal, has_author || has_deps);
            if (has_author) renderFactRow(ctrl->tr(L"作者", L"Author"), utf::utf8ToWide(p.manifest.author), false, pal, has_deps);
            if (has_deps) {
              std::string joined;
              for (size_t i = 0; i < p.manifest.depends_on.size(); ++i) {
                if (i > 0) joined += ", ";
                joined += p.manifest.depends_on[i];
              }
              renderFactRow(ctrl->tr(L"前置依赖", L"Dependencies"), utf::utf8ToWide(joined), true, pal, false);
            }
          });
        });
      });
    });
  });
}

void renderMarketEntryDetailPage(const std::shared_ptr<AppController>& ctrl,
                                 const plugin::MarketCatalogEntry& entry,
                                 const DshPalette& pal,
                                 el::State<PluginViewRoute> route,
                                 el::State<std::string> active_tab,
                                 el::State<std::optional<plugin::MarketCatalogEntry>> confirm_install_entry) {
  el::ui::Key(fnv1a64("mkt_detail:" + entry.id), [&]() {
    const bool en = ctrl->isEnglish();
    const std::wstring title = utf::utf8ToWide(en ? entry.name_en : entry.name_zh);
    const std::wstring desc = utf::utf8ToWide(en ? entry.desc_en : entry.desc_zh);
    const std::string ver = entry.bundle_manifest.value("version", std::string{"1.0.0"});
    const std::string pkg = entry.bundle_manifest.value("package_name", entry.id);
    const std::string icon = entry.bundle_manifest.value("icon", std::string{"puzzle"});
    const bool installed = ctrl->pluginManager().getPluginInfo(entry.id).has_value();

    std::string detail_u8;
    if (entry.bundle_manifest.is_object()) {
      const char* pref_key = en ? "detail_en" : "detail_zh";
      const char* alt_key = en ? "detail_zh" : "detail_en";
      for (const char* k : {pref_key, "detail", "readme", alt_key}) {
        if (entry.bundle_manifest.contains(k) && entry.bundle_manifest[k].is_string() &&
            !entry.bundle_manifest[k].get_ref<const std::string&>().empty()) {
          detail_u8 = entry.bundle_manifest[k].get<std::string>();
          break;
        }
      }
    }

    el::ui::Column(el::Mod().fillMaxWidth().gapSize(24.f), [&]() {
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(16.f), [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center), [&]() {
          renderBreadcrumbBar(ctrl->tr(L"发现", L"Discover"), pal, [route, active_tab]() mutable {
            active_tab.set("discover");
            route.set({PluginViewRoute::Kind::List, {}, false, {}});
          });
        });

        el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(12.f), [&]() {
          renderPluginArtworkTile(entry.id, icon, pal, 48.f, 36.f, 16.f);
          el::ui::Box(el::Mod().growWeight(1.f));
          emitDetailBtn(
              installed ? ctrl->tr(L"查看已安装插件", L"View Installed") : ctrl->tr(L"一键安装并启用", L"Install & Enable"),
              [ctrl, route, active_tab, confirm_install_entry, entry_copy = entry, installed]() mutable {
                if (installed) {
                  if (auto conn = ctrl->connectorsController()) conn->clearActivationPrompt();
                  active_tab.set("installed");
                  route.set({PluginViewRoute::Kind::PackageDetail, entry_copy.id, false, "discover"});
                } else {
                  confirm_install_entry.set(std::move(entry_copy));
                }
              },
              installed ? el::ui::ButtonType::Default : el::ui::ButtonType::Primary, el::ControlSize::Sm);
        });
      });

      el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
        el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
          renderDetailText(title, 20.f, 600, el::Tk::kColorTextPrimary);
          if (const std::wstring ver_tag = formatVersionBadge(ver); !ver_tag.empty()) {
            renderPluginStatusTag(ver_tag, PluginTagTone::Neutral, pal);
          }
          if (installed) renderPluginStatusTag(ctrl->tr(L"已安装", L"Installed"), PluginTagTone::Success, pal);
        });
        renderDetailText(utf::utf8ToWide(pkg), 12.f, 400, el::Tk::kColorTextPlaceholder, {}, true, false, true);
        if (!desc.empty()) {
          renderDetailText(desc, 13.5f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth().padding(0.f, 4.f, 0.f, 0.f));
        }
      });

      if (!detail_u8.empty()) {
        el::ui::Key(fnv1a64("mkt_detail:markdown"), [&]() {
          renderMarkdownDetailCard(ctrl, pal, detail_u8, true);
        });
      }

      el::ui::Key(fnv1a64("mkt_detail:facts"), [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
          renderDetailSectionTitle(ctrl->tr(L"来源信息", L"Source"));
          el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
            if (!entry.author.empty()) renderFactRow(ctrl->tr(L"作者", L"Author"), utf::utf8ToWide(entry.author), false, pal, true);
            if (!entry.source_registry.empty()) renderFactRow(ctrl->tr(L"索引来源", L"Registry"), utf::utf8ToWide(entry.source_registry), true, pal, true);
            renderFactRow(ctrl->tr(L"版本", L"Version"), utf::utf8ToWide(ver), false, pal, false);
          });
        });
      });
    });
  });
}

void renderPluginInstallModal(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              el::State<bool> open,
                              el::State<PluginViewRoute> route,
                              el::State<std::string> active_tab) {
  el::ui::Key(fnv1a64("plugin_install_modal"), [&]() {
    struct CachedPkgPreview {
      std::wstring path;
      bool valid = false;
      plugin::PackagePreviewInfo info;
      std::wstring error;
    };
    auto path_draft = el::ui::UseState(std::wstring{});
    auto enable_now = el::ui::UseState(true);
    auto guide_open = el::ui::UseState(false);
    auto err_text = el::ui::UseState(std::wstring{});
    auto pkg_cache = el::ui::UseState<CachedPkgPreview>(CachedPkgPreview{});

    const std::wstring cur_trimmed = trimWide(path_draft.get());
    const bool is_dshn = isDshnPathW(cur_trimmed);
    if (is_dshn && pkg_cache.peek().path != cur_trimmed) {
      CachedPkgPreview next;
      next.path = cur_trimmed;
      if (cur_trimmed.starts_with(L"\\\\") || cur_trimmed.starts_with(L"//")) {
        next.error = std::wstring(ctrl->tr(
            L"请先将 .dshn 插件包复制到本机磁盘后再安装。",
            L"Copy the .dshn package to a local disk before installing."));
      } else if (auto inspected = ctrl->inspectPluginPackage(std::filesystem::path(cur_trimmed)); inspected) {
        next.valid = true;
        next.info = std::move(inspected.value());
      } else {
        next.error = utf::utf8ToWide(inspected.error().message);
      }
      pkg_cache.mutate() = std::move(next);
    } else if (!is_dshn && !pkg_cache.peek().path.empty()) {
      pkg_cache.mutate() = CachedPkgPreview{};
    }

    const CachedPkgPreview& cur_pkg = pkg_cache.peek();
    const bool blocked_by_pkg = is_dshn && (!cur_pkg.valid || !cur_pkg.info.platform_supported);

    auto submitInstall = [ctrl, open, path_draft, enable_now, err_text, route, active_tab, blocked_by_pkg]() mutable {
      if (blocked_by_pkg) return;
      const std::wstring raw = trimWide(path_draft.peek());
      if (raw.empty()) return;
      const std::string trimmed_u8 = trimAscii(utf::wideToUtf8(raw));

      // 拦截 UNC 网络共享路径，避免在 UI 线程同步探测 SMB 超时冻结界面
      if (trimmed_u8.starts_with("\\\\") || trimmed_u8.starts_with("//")) {
        err_text.set(std::wstring(ctrl->tr(
            L"为避免网络共享阻塞，请先将扩展包复制到本机磁盘后再安装。",
            L"UNC network paths are not supported directly. Copy the package to a local disk first.")));
        return;
      }

      const std::string official_id = UiPluginHost::resolveOfficialPluginId(ctrl->pluginManager(), trimmed_u8);
      const std::filesystem::path fs_path(raw);
      std::error_code ec;
      const bool is_local_target =
          std::filesystem::exists(fs_path / "plugin.json", ec) || std::filesystem::is_regular_file(fs_path, ec);
      if (!official_id.empty() && !is_local_target) {
        if (auto info = ctrl->pluginManager().getPluginInfo(official_id);
            info && info->manifest.source == plugin::PluginSource::Builtin && !info->manifest.hidden_from_manager) {
          path_draft.set(L"");
          err_text.set(L"");
          open.set(false);
          const auto conn = ctrl->connectorsController();
          if (info->manifest.official_connector && !info->installed) {
            // 命中未安装官方连接器：立即关闭普通添加弹窗并拉起四阶段即时安装向导
            if (conn) conn->startOfficialConnectorInstall(official_id);
            return;
          }
          if (enable_now.peek()) {
            if (info->manifest.official_connector) {
              if (conn) conn->setOfficialConnectorEnabledAsync(official_id, true, /*trigger_activation=*/false);
            } else {
              ctrl->setPluginEnabledUi(official_id, true);
            }
          }
          if (conn) conn->clearActivationPrompt();
          active_tab.set("installed");
          route.set({PluginViewRoute::Kind::PackageDetail, official_id, false, {}});
          return;
        }
      }

      err_text.set(L"");
      ctrl->installPluginFromPathAsync(
          fs_path, enable_now.peek(),
          [ctrl, path_draft, err_text, open, active_tab, route](Result<std::string> res) mutable {
            if (!res) {
              if (err_text.valid()) err_text.set(utf::utf8ToWide(res.error().message));
              return;
            }
            if (auto conn = ctrl->connectorsController()) conn->clearActivationPrompt();
            if (path_draft.valid()) path_draft.set(L"");
            if (err_text.valid()) err_text.set(L"");
            if (open.valid()) open.set(false);
            if (active_tab.valid()) active_tab.set("installed");
            if (route.valid()) route.set({PluginViewRoute::Kind::PackageDetail, res.value(), false, {}});
          });
    };

    el::ui::DialogProps dp;
    dp.title = ctrl->tr(L"安装第三方插件", L"Install a third-party plugin");
    dp.width = 560.f;
    dp.onClose = [open, err_text]() mutable { err_text.set(L""); open.set(false); };

    el::ui::Dialog(
        dp,
        [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
            renderDetailText(
                ctrl->tr(L"选择 .dshn 插件安装包或本地扩展包目录，也可填写官方插件标识 / @deepseek-ai/... 包名直接启用。",
                         L"Select a .dshn plugin package or local bundle folder, or enter an official plugin ID / @deepseek-ai/... package name."),
                13.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());

            el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
              el::ui::InputProps in;
              in.value = path_draft.get();
              in.placeholder = ctrl->tr(L".dshn 安装包路径、本地目录路径或官方插件 ID",
                                        L".dshn package path, local folder path, or official plugin ID");
              in.invalid = !err_text.get().empty() || (is_dshn && !cur_pkg.valid);
              in.size = el::ControlSize::Sm;
              in.onChange = [path_draft, err_text](std::wstring v) mutable {
                path_draft.set(std::move(v));
                err_text.set(L"");
              };
              in.onSubmit = submitInstall;
              el::ui::Input(in, el::Mod().growWeight(1.f));

              emitDetailBtn(
                  ctrl->tr(L"选择 .dshn…", L"Select .dshn…"),
                  [ctrl, path_draft, err_text]() mutable {
                    if (const std::wstring chosen = ctrl->pickPackageFileForPluginInstall(); !chosen.empty()) {
                      path_draft.set(chosen);
                      err_text.set(L"");
                    }
                  },
                  el::ui::ButtonType::Primary, el::ControlSize::Sm);

              emitDetailBtn(
                  ctrl->tr(L"选择目录…", L"Folder…"),
                  [ctrl, path_draft, err_text]() mutable {
                    if (const std::wstring chosen = ctrl->pickDirectoryForPluginInstall(); !chosen.empty()) {
                      path_draft.set(chosen);
                      err_text.set(L"");
                    }
                  },
                  el::ui::ButtonType::Default, el::ControlSize::Sm);
            });

            if (is_dshn) {
              el::ui::Key(fnv1a64("install_modal:pkg_preview"), [&]() {
                if (cur_pkg.valid) {
                  renderPackagePreviewCard(ctrl, pal, cur_pkg.info);
                } else if (!cur_pkg.error.empty()) {
                  el::ui::Box(el::Mod().fillMaxWidth().background(pal.hover_danger).radius(8.f).padding(10.f, 8.f), [&]() {
                    renderDetailText(cur_pkg.error, 12.f, 400, el::Tk::kColorDanger, el::Mod().fillMaxWidth());
                  });
                }
              });
            }

            if (const std::wstring cur_err = err_text.get(); !cur_err.empty()) {
              renderDetailText(cur_err, 12.f, 400, el::Tk::kColorDanger, el::Mod().fillMaxWidth());
            }

            el::ui::CheckboxProps cb;
            cb.checked = enable_now.get();
            cb.label = ctrl->tr(L"安装完成后立即启用", L"Enable immediately after install");
            cb.onChange = [enable_now](bool v) mutable { enable_now.set(v); };
            el::ui::Checkbox(cb);

            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod().padding(4.f, 3.f).gapSize(4.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                [guide_open](el::Event& ev) mutable {
                  if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                    guide_open.set(!guide_open.peek());
                    return true;
                  }
                  return false;
                },
                [&]() {
                  renderAnimatedChevron(guide_open.get(), 12.f, pal.text_secondary);
                  renderDetailText(guide_open.get() ? ctrl->tr(L"收起引导", L"Hide guide")
                                                    : ctrl->tr(L"插件安装引导和示例", L"Plugin guide & examples"),
                                   12.5f, 400, el::Tk::kColorTextSecondary);
                });

            if (guide_open.get()) {
              el::ui::Key(fnv1a64("install_modal:guide"), [&]() {
                el::ui::Column(
                    el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_hairline, 1.f).radius(8.f).padding(12.f, 10.f).gapSize(6.f),
                    [&]() {
                      renderDetailText(
                          ctrl->tr(L"• .dshn 安装包（推荐）：由 dsh_cli --plugins pack 打包的零依赖 ZIP 安装包，支持原生可执行程序（runtime.type=\"native\"）、WebView 主页面/侧栏、MCP 工具、技能与命令，安装或升级时自动保留配置与数据。\n• 本地扩展包目录：包含 plugin.json 的目录，安装后复制至 $DSH_HOME/plugins/<id>。\n• 官方按需或隐藏插件：可直接输入插件 ID 或包名，例如 browser-use、subagent-codex、@deepseek-ai/dsh-experimental-ralph-bundle。",
                                   L"• .dshn package (recommended): self-contained ZIP archive built with dsh_cli --plugins pack, supporting native binaries (runtime.type=\"native\"), WebView pages/dock tabs, MCP tools, skills, and commands.\n• Local bundle folder: directory containing plugin.json, copied to $DSH_HOME/plugins/<id>.\n• Official plugins: enter an ID or package name such as browser-use, subagent-codex, or @deepseek-ai/dsh-experimental-ralph-bundle."),
                          12.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
                      el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                        for (const wchar_t* sample : {L"browser-use", L"subagent-codex", L"@deepseek-ai/dsh-experimental-ralph-bundle"}) {
                          const std::wstring sample_w(sample);
                          el::ui::Key(fnv1a64("inst_sample:" + utf::wideToUtf8(sample_w)), [&]() {
                            emitDetailBtn(sample_w, [path_draft, err_text, sample_w]() mutable {
                              path_draft.set(sample_w);
                              err_text.set(L"");
                            }, el::ui::ButtonType::Default, el::ControlSize::Sm);
                          });
                        }
                      });
                    });
              });
            }

            el::ui::Row(
                el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_hairline, 1.f).radius(8.f).padding(10.f, 8.f).gapSize(8.f).alignItems(el::Align::Start),
                [&]() {
                  renderDshIcon(DshIcon::InfoCircle, 14.f, pal.warning);
                  renderDetailText(
                      ctrl->tr(L"请确认插件来源可信。插件在本机以你的权限运行，来源不明的插件可能损坏 DeepSeek Harness 或泄露你的数据。",
                               L"Verify the plugin source. Plugins run locally with your permissions and untrusted plugins can access your data."),
                      11.5f, 400, el::Tk::kColorTextSecondary, el::Mod().growWeight(1.f));
                });
          });
        },
        open.get(),
        [&]() {
          el::ui::Row(el::Mod().gapSize(8.f), [&]() {
            emitDetailBtn(ctrl->tr(L"取消", L"Cancel"), [open, err_text]() mutable { err_text.set(L""); open.set(false); });
            emitDetailBtn(ctrl->tr(L"安装", L"Install"), submitInstall,
                          el::ui::ButtonType::Primary, el::ControlSize::Md, cur_trimmed.empty() || blocked_by_pkg);
          });
        });
  });
}

void renderPluginUninstallModal(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal,
                                el::State<std::string> confirm_uninstall_id,
                                el::State<PluginViewRoute> route) {
  (void)pal;
  el::ui::Key(fnv1a64("plugin_uninstall_modal"), [&]() {
    auto purge_data = el::ui::UseState(false);
    auto was_open = el::ui::UseState(false);
    auto cached_name = el::ui::UseState(std::wstring{});
    const std::string pid = confirm_uninstall_id.get();
    const bool open = !pid.empty();
    if (open && !was_open.peek()) {
      was_open.mutate() = true;
      purge_data.mutate() = false;
    } else if (!open && was_open.peek()) {
      was_open.mutate() = false;
    }
    if (open) {
      std::wstring display_name = utf::utf8ToWide(pid);
      if (auto info = ctrl->pluginManager().getPluginInfo(pid)) {
        display_name = utf::utf8ToWide(ctrl->isEnglish() ? info->manifest.name_en : info->manifest.name_zh);
      }
      if (cached_name.peek() != display_name) cached_name.mutate() = std::move(display_name);
    }

    const std::wstring& shown_name = cached_name.peek();
    const std::wstring dlg_title =
        shown_name.empty()
            ? std::wstring{}
            : (ctrl->isEnglish() ? (L"Uninstall \"" + shown_name + L"\"?") : (L"卸载「" + shown_name + L"」？"));
    auto closeModal = [confirm_uninstall_id, open]() mutable {
      if (!open) return;
      confirm_uninstall_id.set(std::string{});
    };
    el::ui::DialogProps dp;
    dp.title = dlg_title;
    dp.width = 430.f;
    dp.onClose = [confirm_uninstall_id]() mutable { confirm_uninstall_id.set(std::string{}); };

    el::ui::Dialog(
        dp,
        [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
            renderDetailText(ctrl->tr(L"卸载后它提供的功能会消失。", L"What it provides goes away once it is uninstalled."),
                             13.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
            el::ui::CheckboxProps cb;
            cb.checked = purge_data.get();
            cb.label = ctrl->tr(L"同时删除插件本地数据（$DSH_HOME/plugin-data）",
                                L"Also delete plugin local data ($DSH_HOME/plugin-data)");
            cb.onChange = [purge_data, open](bool v) mutable {
              if (!open) return;
              purge_data.set(v);
            };
            el::ui::Checkbox(cb);
          });
        },
        open,
        [&]() {
          el::ui::Row(el::Mod().gapSize(8.f), [&]() {
            emitDetailBtn(ctrl->tr(L"取消", L"Cancel"), closeModal);
            emitDetailBtn(
                ctrl->tr(L"卸载", L"Uninstall"),
                [ctrl, confirm_uninstall_id, purge_data, route, pid, open]() mutable {
                  if (!open) return;
                  const bool do_purge = purge_data.peek();
                  confirm_uninstall_id.set(std::string{});
                  ctrl->uninstallExternalPluginUi(pid, do_purge);
                  route.set({PluginViewRoute::Kind::List, {}, false, {}});
                },
                el::ui::ButtonType::Danger);
          });
        });
  });
}

}  // namespace dsh::ui
