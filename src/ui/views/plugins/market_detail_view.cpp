#include "ui/views/plugins/plugins_views.h"

#include "base/utf.h"
#include "ui/state/connectors_controller.h"
#include "ui/views/plugins/plugin_form_primitives.h"

#include <string>

namespace dsh::ui {

void renderMarketEntryDetailPage(const std::shared_ptr<AppController>& ctrl,
                                 const plugin::MarketCatalogEntry& entry,
                                 const DshPalette& pal,
                                 el::State<PluginViewRoute> route,
                                 el::State<std::string> active_tab,
                                 el::State<std::optional<plugin::MarketCatalogEntry>> confirm_install_entry) {
  el::ui::Key(pluginFormKeyHash("mkt_detail:" + entry.id), [&]() {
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
          renderPluginBreadcrumbBar(ctrl->tr(L"发现", L"Discover"), pal, [route, active_tab]() mutable {
            active_tab.set("discover");
            route.set({PluginViewRoute::Kind::List, {}, false, {}, {}});
          });
        });

        el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(12.f), [&]() {
          renderPluginArtworkTile(entry.id, icon, pal, 48.f, 36.f, 16.f);
          el::ui::Box(el::Mod().growWeight(1.f));
          const bool install_disabled = !installed && !entry.compatible;
          emitPluginDetailBtn(
              installed ? ctrl->tr(L"查看已安装插件", L"View Installed") : ctrl->tr(L"一键安装并启用", L"Install & Enable"),
              [ctrl, route, active_tab, confirm_install_entry, entry_copy = entry, installed]() mutable {
                if (installed) {
                  if (auto conn = ctrl->connectorsController()) conn->clearActivationPrompt();
                  active_tab.set("installed");
                  route.set({PluginViewRoute::Kind::PackageDetail, entry_copy.id, false, "discover", {}});
                } else if (entry_copy.compatible) {
                  confirm_install_entry.set(std::move(entry_copy));
                }
              },
              installed ? el::ui::ButtonType::Default : el::ui::ButtonType::Primary,
              el::ControlSize::Sm, install_disabled);
        });
      });

      el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
        el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center).wrapItems(true), [&]() {
          renderPluginDetailText(title, 20.f, 600, el::Tk::kColorTextPrimary);
          if (const std::wstring ver_tag = formatPluginVersionBadge(ver); !ver_tag.empty()) {
            renderPluginStatusTag(ver_tag, PluginTagTone::Neutral, pal);
          }
          if (installed) renderPluginStatusTag(ctrl->tr(L"已安装", L"Installed"), PluginTagTone::Success, pal);
          if (!entry.compatible) {
            renderPluginStatusTag(ctrl->tr(L"不兼容", L"Incompatible"), PluginTagTone::Danger, pal);
          }
        });
        renderPluginDetailText(utf::utf8ToWide(pkg), 12.f, 400, el::Tk::kColorTextPlaceholder, {}, true, false, true);
        if (!desc.empty()) {
          renderPluginDetailText(desc, 13.5f, 400, el::Tk::kColorTextSecondary,
                                 el::Mod().fillMaxWidth().padding(0.f, 4.f, 0.f, 0.f));
        }
        if (!entry.labels.empty()) {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).padding(0.f, 4.f, 0.f, 0.f).wrapItems(true), [&]() {
            for (const auto& lb : entry.labels) {
              if (!lb.empty()) renderPluginStatusTag(L"#" + utf::utf8ToWide(lb), PluginTagTone::Outline, pal);
            }
          });
        }
      });

      // 不兼容警示横幅：反映 engines.dsh 版本约束评估结果
      if (!entry.compatible) {
        el::ui::Row(
            el::Mod().fillMaxWidth().background(pal.hover_danger).border(pal.danger.withAlpha(0.4f), 1.f)
                .radius(10.f).padding(12.f, 10.f).gapSize(10.f).alignItems(el::Align::Start),
            [&]() {
              renderDshIcon(DshIcon::InfoCircle, 15.f, pal.danger);
              el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                renderPluginDetailText(ctrl->tr(L"当前 DSH 版本与该插件不兼容", L"Incompatible with current DSH version"),
                                       13.f, 600, el::Tk::kColorDanger);
                if (!entry.compatibility_reason.empty()) {
                  renderPluginDetailText(utf::utf8ToWide(entry.compatibility_reason), 12.f, 400, el::Tk::kColorDanger,
                                         el::Mod().fillMaxWidth(), true);
                }
              });
            });
      }

      // 优先展示内联详述；无内联详述且存在 readme_url/repository 时异步拉取远程 Markdown
      if (!detail_u8.empty()) {
        el::ui::Key(pluginFormKeyHash("mkt_detail:markdown"), [&]() {
          renderPluginMarkdownDetailCard(ctrl, pal, detail_u8, true);
        });
      } else if (!entry.readme_url.empty() || !entry.repository.empty()) {
        if (auto msvc = ctrl->pluginManager().services().get<plugin::PluginMarketService>()) {
          using DS = plugin::MarketDetailFetchState::Status;
          const auto rdet = msvc->getRemoteDetail(entry.source_registry + "\n" + entry.id);
          if (rdet.status == DS::Idle) msvc->fetchRemoteDetailAsync(entry);
          if (rdet.status == DS::Ready && !rdet.markdown.empty()) {
            el::ui::Key(pluginFormKeyHash("mkt_detail:remote_markdown"), [&]() {
              renderPluginMarkdownDetailCard(ctrl, pal, rdet.markdown, true);
            });
          } else if (rdet.status == DS::Idle || rdet.status == DS::Loading) {
            renderPluginDetailText(ctrl->tr(L"正在加载远程说明文档…", L"Loading remote documentation…"),
                                   12.5f, 400, el::Tk::kColorTextSecondary);
          } else if (rdet.status == DS::Failed && !rdet.error.empty()) {
            renderPluginDetailText(
                std::wstring(ctrl->tr(L"远程说明文档加载失败：", L"Failed to load README: ")) + utf::utf8ToWide(rdet.error),
                12.f, 400, el::Tk::kColorTextPlaceholder);
          }
        }
      }

      if (!entry.versions.empty()) {
        el::ui::Key(pluginFormKeyHash("mkt_detail:versions"), [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
            renderPluginDetailSectionTitle(ctrl->tr(L"版本列表", L"Versions"), std::to_wstring(entry.versions.size()));
            el::ui::Column(
                el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 1.f).radius(12.f).padding(14.f, 4.f),
                [&]() {
                  for (size_t vi = 0; vi < entry.versions.size(); ++vi) {
                    const auto& mv = entry.versions[vi];
                    el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
                      el::ui::Row(el::Mod().fillMaxWidth().padding(0.f, 9.f).gapSize(8.f).alignItems(el::Align::Center), [&]() {
                        renderPluginDetailText(formatPluginVersionBadge(mv.version), 13.f, 600, el::Tk::kColorTextPrimary, {}, true);
                        renderPluginStatusTag(mv.compatible ? ctrl->tr(L"兼容", L"Compatible") : ctrl->tr(L"不兼容", L"Incompatible"),
                                              mv.compatible ? PluginTagTone::Success : PluginTagTone::Danger, pal);
                        if (!mv.engines_dsh.empty()) {
                          renderPluginStatusTag(L"dsh " + utf::utf8ToWide(mv.engines_dsh), PluginTagTone::Outline, pal);
                        }
                        el::ui::Box(el::Mod().growWeight(1.f));
                        if (!mv.published_at.empty()) {
                          renderPluginDetailText(utf::utf8ToWide(mv.published_at.substr(0, 10)), 12.f, 400,
                                                 el::Tk::kColorTextPlaceholder, {}, true);
                        }
                      });
                      if (!mv.summary.empty()) {
                        renderPluginDetailText(utf::utf8ToWide(mv.summary), 12.f, 400, el::Tk::kColorTextSecondary,
                                               el::Mod().fillMaxWidth().padding(0.f, 0.f, 0.f, 8.f));
                      } else if (!mv.compatible && !mv.compatibility_reason.empty()) {
                        renderPluginDetailText(utf::utf8ToWide(mv.compatibility_reason), 11.5f, 400, el::Tk::kColorDanger,
                                               el::Mod().fillMaxWidth().padding(0.f, 0.f, 0.f, 8.f), true);
                      }
                      if (vi + 1 < entry.versions.size()) {
                        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
                      }
                    });
                  }
                });
          });
        });
      }

      el::ui::Key(pluginFormKeyHash("mkt_detail:facts"), [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
          renderPluginDetailSectionTitle(ctrl->tr(L"来源信息", L"Source"));
          el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
            if (!entry.author.empty()) renderPluginFactRow(ctrl->tr(L"作者", L"Author"), utf::utf8ToWide(entry.author), false, pal, true);
            if (!entry.source_registry.empty()) {
              renderPluginFactRow(ctrl->tr(L"索引来源", L"Registry"), utf::utf8ToWide(entry.source_registry), true, pal, true);
            }
            if (!entry.repository.empty()) {
              renderPluginFactRow(ctrl->tr(L"代码仓库", L"Repository"), utf::utf8ToWide(entry.repository), true, pal, true);
            }
            renderPluginFactRow(ctrl->tr(L"版本", L"Version"), utf::utf8ToWide(ver), false, pal, false);
          });
        });
      });
    });
  });
}

}  // namespace dsh::ui
