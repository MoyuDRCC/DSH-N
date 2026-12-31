#include "ui/views/shell/shell_views.h"
#include "ui/views/plugins/plugins_views.h"

#include "agent/preset_registry.h"
#include "base/utf.h"
#include "ui/state/connectors_controller.h"
#include "ui/views/plugins/connector_account_view.h"
#include "ui/views/plugins/connector_preview_image.h"
#include "ui/views/plugins/connectors_tab_view.h"
#include "ui/views/plugins/custom_mcp_views.h"
#include "ui/views/plugins/plugin_install_modal.h"
#include "ui/views/plugins/plugins_header_bar.h"
#include "ui/views/plugins/plugins_workspace_view.h"
#include "ui/widgets/form_controls.h"

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <string>
#include <unordered_set>
#include <vector>

namespace dsh::ui {
namespace {

struct DiscoverFilterState {
  std::wstring query;
  std::string filter = "all";
  std::string source;
  std::string category;
  std::string label;
  std::string sort = "default";
  bool sort_asc = true;
};

template <typename Fn>
void updateDiscover(const el::State<DiscoverFilterState>& st, Fn&& fn) { fn(st.mutate()); st.touch(); }

uint64_t fnv1a64(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) { h ^= static_cast<uint64_t>(c); h *= 1099511628211ULL; }
  return h;
}

std::string trimAscii(std::string_view sv) {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
  return std::string(sv);
}

std::wstring toLowerW(std::wstring_view s) {
  std::wstring out;
  out.reserve(s.size());
  for (wchar_t ch : s) out.push_back(static_cast<wchar_t>(std::towlower(ch)));
  return out;
}

bool stopRowClickBubble(el::Event& ev) {
  if (((ev.type == el::EventType::PointerDown || ev.type == el::EventType::PointerUp) && ev.button == 0) ||
      (ev.type == el::EventType::KeyDown && (ev.vk == el::Key::kEnter || ev.vk == el::Key::kSpace))) {
    ev.stop();
    return true;
  }
  return false;
}

void renderViewText(std::wstring_view text, float size, int weight, el::TokenId color_tok,
                    el::Modifier mod = {}, bool mono = false, bool one_line = false, bool selectable = false) {
  const el::TokenId ftok = mono ? el::Tk::kFontMono : el::Tk::kFontBase;
  el::FontSpec f = el::Tok::font(ftok);
  f.size = size; f.weight = weight; f.lineHeight = 0.f;
  el::ui::TextProps tp{text, ftok, color_tok};
  tp.fontSpec = &f; tp.selectable = selectable;
  if (one_line) { tp.maxLines = 1; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

void emitPluginBtn(std::wstring_view label, std::function<void()> on_click,
                   el::ui::ButtonType type = el::ui::ButtonType::Default,
                   el::ControlSize sz = el::ControlSize::Md, bool disabled = false) {
  el::ui::ButtonProps b;
  b.label = label; b.type = type; b.size = sz; b.disabled = disabled; b.onClick = std::move(on_click);
  el::ui::Button(b);
}



// 无边框轻盈悬停插件行（官方连接器无实验性角标、16px 图标框，行内开启时触发激活引导弹窗）
void renderPluginListCard(const std::shared_ptr<AppController>& ctrl,
                          const plugin::PluginRuntimeInfo& p,
                          const DshPalette& pal,
                          bool show_switch,
                          std::function<void()> on_open) {
  const auto conn = ctrl->connectorsController();
  const bool is_official = p.manifest.official_connector;
  const bool sw_busy = is_official && conn && conn->isOfficialConnectorBusy(p.manifest.id);
  const std::wstring title = translateUtf8Pair(p.manifest.name_zh, p.manifest.name_en);
  const std::wstring desc = translateUtf8Pair(p.manifest.desc_zh, p.manifest.desc_en);
  const bool is_problem = (p.state == plugin::PluginState::Failed || p.state == plugin::PluginState::BlockedByDependency);

  el::ui::Key(fnv1a64("plug_card:" + p.manifest.id), [&]() {
    renderHoverSurface(
        el::LayoutKind::Column,
        el::Mod().fillMaxWidth().padding(10.f, 9.f).gapSize(4.f).cursorShape(el::CursorShape::Hand),
        el::Color(0u), pal.bg_hover, 20.f, el::Color(0u), 0.f,
        el::ui::makeActivatableHandler(std::move(on_open)),
        [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(14.f).alignItems(el::Align::Center), [&]() {
            renderPluginArtworkTile(p.manifest.id, p.manifest.icon, pal, 48.f, 36.f, 16.f);
            el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
              el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                renderViewText(title, 14.f, 500, el::Tk::kColorTextPrimary, {}, false, true);
                if (p.manifest.experimental && !is_official) {
                  renderPluginStatusTag(ctrl->tr(L"实验性", L"Experimental"), PluginTagTone::Info, pal);
                }
                if (is_problem) {
                  renderPluginStatusTag(
                      p.state == plugin::PluginState::BlockedByDependency
                          ? ctrl->tr(L"未运行", L"Not running") : ctrl->tr(L"异常", L"Problem"),
                      PluginTagTone::Danger, pal);
                }
              });
              el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
              df.size = 13.f; df.lineHeight = 18.f;
              el::ui::TextProps dtp{desc, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
              dtp.fontSpec = &df; dtp.maxLines = 1; dtp.ellipsis = true;
              el::ui::Text(dtp, el::Mod().fillMaxWidth());
            });

            // 可选启停的插件在列表行尾始终提供一键开关
            if (show_switch || !p.manifest.default_enabled || p.manifest.user_toggleable) {
              el::ui::Box(
                  el::Mod().padding(2.f, 2.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                  &stopRowClickBubble,
                  [&]() {
                    // 绑定 enabled_intent 而非运行态 Active；官方连接器在已安装列表开启时触发激活引导
                    renderMonochromeSwitch(
                        pal, p.enabled_intent, sw_busy,
                        [ctrl, conn, is_official, pid = p.manifest.id](bool next_on) {
                          if (is_official) {
                            if (conn) conn->setOfficialConnectorEnabledAsync(pid, next_on, /*trigger_activation=*/true);
                          } else {
                            ctrl->setPluginEnabledUi(pid, next_on);
                          }
                        });
                  });
            }
          });

          if (is_problem && !p.last_error.empty()) {
            renderViewText(utf::utf8ToWide(p.last_error), 12.f, 400, el::Tk::kColorDanger,
                           el::Mod().padding(62.f, 0.f, 0.f, 0.f), false, true);
          }
        },
        pal.bg_active, true);
  });
}

std::string extractMarketSourceUrl(const plugin::MarketCatalogEntry& entry) {
  if (entry.bundle_manifest.is_object()) {
    if (auto it = entry.bundle_manifest.find("repository"); it != entry.bundle_manifest.end()) {
      if (it->is_string() && !it->get_ref<const std::string&>().empty()) return it->get<std::string>();
      if (it->is_object() && it->contains("url") && (*it)["url"].is_string() && !(*it)["url"].get_ref<const std::string&>().empty()) {
        return (*it)["url"].get<std::string>();
      }
    }
    if (auto it = entry.bundle_manifest.find("homepage");
        it != entry.bundle_manifest.end() && it->is_string() && !it->get_ref<const std::string&>().empty()) {
      return it->get<std::string>();
    }
  }
  return entry.source_registry;
}

std::vector<std::string> extractEntryCategories(const plugin::MarketCatalogEntry& entry) {
  std::vector<std::string> out;
  if (!entry.bundle_manifest.is_object()) return out;
  auto pushCat = [&](const nlohmann::json& v) {
    if (!v.is_string()) return;
    const std::string s = trimAscii(v.get_ref<const std::string&>());
    if (!s.empty() && std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
  };
  auto scanObj = [&](const nlohmann::json& obj) {
    if (!obj.is_object()) return;
    if (obj.contains("category")) pushCat(obj["category"]);
    if (obj.contains("categories") && obj["categories"].is_array()) {
      for (const auto& x : obj["categories"]) pushCat(x);
    }
  };
  scanObj(entry.bundle_manifest);
  if (entry.bundle_manifest.contains("metadata")) scanObj(entry.bundle_manifest["metadata"]);
  return out;
}

std::string extractEntryPublishedKey(const plugin::MarketCatalogEntry& entry) {
  if (!entry.bundle_manifest.is_object()) return {};
  for (const char* k : {"published_at", "publishedAt", "updated_at", "updatedAt", "date", "created_at"}) {
    auto it = entry.bundle_manifest.find(k);
    if (it == entry.bundle_manifest.end()) continue;
    if (it->is_string() && !it->get_ref<const std::string&>().empty()) return it->get<std::string>();
    if (it->is_number_integer()) return std::to_string(it->get<int64_t>());
  }
  return {};
}

std::wstring shortenRegistryLabel(std::string_view url) {
  std::string s(url);
  if (s.starts_with("git+")) s.erase(0, 4);
  if (const size_t scheme = s.find("://"); scheme != std::string::npos) s.erase(0, scheme + 3);
  if (const size_t q = s.find('?'); q != std::string::npos) s.erase(q);
  if (s.size() > 38) s = s.substr(0, 35) + "...";
  return utf::utf8ToWide(s);
}

void renderFilterPill(std::wstring_view label, bool on, const DshPalette& pal, std::function<void()> on_click) {
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod().fixedHeight(24.f).padding(10.f, 0.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
      on ? pal.bg_preview_badge : pal.bg_module_platform,
      on ? pal.bg_preview_badge : pal.bg_hover,
      999.f, on ? pal.border_card : el::Color(0u), on ? 1.f : 0.f,
      [cb = std::move(on_click)](el::Event& ev) {
        if (ev.type == el::EventType::PointerDown && ev.button == 0) { if (cb) cb(); return true; }
        return false;
      },
      [&]() { renderViewText(label, 11.5f, on ? 600 : 400, on ? el::Tk::kColorPrimary : el::Tk::kColorTextSecondary); });
}

// 渲染「发现」插件安装二次确认弹窗（展示名称、ID、版本、简介与来源地址）
void renderMarketInstallConfirmModal(const std::shared_ptr<AppController>& ctrl,
                                     const DshPalette& pal,
                                     el::State<std::optional<plugin::MarketCatalogEntry>> confirm_install_entry) {
  const auto pending = confirm_install_entry.get();
  const plugin::MarketCatalogEntry* target = pending.has_value() ? &(*pending) : nullptr;
  const std::string pid = target ? target->id : std::string{};
  const bool en = ctrl->isEnglish();
  const std::wstring title = target ? utf::utf8ToWide(en ? target->name_en : target->name_zh) : std::wstring{};
  const std::wstring dlg_title = en ? (L"Install " + title) : (L"安装 " + title);

  el::ui::Key(fnv1a64("mkt_install_confirm_dlg"), [&]() {
    el::ui::DialogProps dp;
    dp.title = dlg_title;
    dp.width = 460.f;
    dp.onClose = [confirm_install_entry]() mutable { confirm_install_entry.set(std::nullopt); };

    el::ui::Dialog(
        dp,
        [&]() {
          if (!target) return;
          const std::wstring desc = utf::utf8ToWide(en ? target->desc_en : target->desc_zh);
          const std::string ver = target->bundle_manifest.value("version", std::string{"1.0.0"});
          const std::wstring ver_w = (ver.starts_with("v") || ver.starts_with("V")) ? utf::utf8ToWide(ver) : (L"v" + utf::utf8ToWide(ver));
          const std::string src_url = extractMarketSourceUrl(*target);
          const std::string icon = target->bundle_manifest.value("icon", std::string{"puzzle"});

          el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
            el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Center), [&]() {
              renderPluginArtworkTile(target->id, icon, pal, 42.f, 30.f, 9.f);
              el::ui::Column(el::Mod().growWeight(1.f).gapSize(3.f), [&]() {
                el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                  renderViewText(title, 14.5f, 600, el::Tk::kColorTextPrimary);
                  renderPluginStatusTag(ver_w, PluginTagTone::Neutral, pal);
                });
                renderViewText(utf::utf8ToWide(target->id), 11.5f, 400, el::Tk::kColorTextPlaceholder, {}, true);
              });
            });
            if (!desc.empty()) renderViewText(desc, 13.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
            if (!target->author.empty() || !src_url.empty()) {
              el::ui::Column(
                  el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_hairline, 1.f).radius(8.f).padding(12.f, 8.f).gapSize(6.f),
                  [&]() {
                    if (!target->author.empty()) {
                      el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f).alignItems(el::Align::Center), [&]() {
                        renderViewText(ctrl->tr(L"作者", L"Author"), 12.f, 400, el::Tk::kColorTextSecondary, el::Mod().growWeight(1.f));
                        renderViewText(utf::utf8ToWide(target->author), 12.f, 400, el::Tk::kColorTextPrimary);
                      });
                    }
                    if (!src_url.empty()) {
                      el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                        renderViewText(ctrl->tr(L"来源地址", L"Source"), 12.f, 400, el::Tk::kColorTextSecondary);
                        renderViewText(utf::utf8ToWide(src_url), 11.5f, 400, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth(), true, false, true);
                      });
                    }
                  });
            }
            el::ui::Row(
                el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_hairline, 1.f).radius(8.f).padding(10.f, 8.f).gapSize(8.f).alignItems(el::Align::Start),
                [&]() {
                  renderDshIcon(DshIcon::InfoCircle, 14.f, pal.warning);
                  renderViewText(ctrl->tr(L"请确认插件来源可信。插件将在本机以你的权限运行。", L"Verify the plugin source. Plugins run locally with your permissions."),
                                 11.5f, 400, el::Tk::kColorTextSecondary, el::Mod().growWeight(1.f));
                });
          });
        },
        target != nullptr,
        [&]() {
          el::ui::Row(el::Mod().gapSize(8.f), [&]() {
            emitPluginBtn(ctrl->tr(L"取消", L"Cancel"), [confirm_install_entry]() mutable { confirm_install_entry.set(std::nullopt); });
            emitPluginBtn(ctrl->tr(L"安装", L"Install"), [ctrl, confirm_install_entry, pid]() mutable {
              confirm_install_entry.set(std::nullopt);
              if (!pid.empty()) ctrl->installMarketPluginUi(pid);
            }, el::ui::ButtonType::Primary, el::ControlSize::Md, target != nullptr && !target->compatible);
          });
        });
  });
}

// 渲染「发现」插件市场标签页（0 源引导 + 多源筛选 + 分类胶囊 + 排序与升降序 + 索引源弹窗）
void renderDiscoverTab(const std::shared_ptr<AppController>& ctrl,
                       const std::vector<plugin::PluginRuntimeInfo>& all_plugins,
                       const DshPalette& pal,
                       el::State<PluginViewRoute> route,
                       el::State<std::string> active_tab,
                       el::State<DiscoverFilterState> df_state,
                       el::State<std::optional<plugin::MarketCatalogEntry>> confirm_install_entry,
                       el::State<bool> sources_modal_open) {
  auto msvc = ctrl->pluginManager().services().get<plugin::PluginMarketService>();
  if (!msvc) return;
  const auto msnap = msvc->snapshot();
  if (!msnap->fetching && !msnap->registry_urls.empty()) msvc->ensureFreshAsync();
  const bool en = ctrl->isEnglish();
  const DiscoverFilterState df = df_state.get();

  el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
    if (msnap->registry_urls.empty()) {
      el::ui::Column(
          el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 1.f).radius(12.f)
              .padding(28.f, 36.f).gapSize(10.f).alignItems(el::Align::Center),
          [&]() {
            renderDshIcon(DshIcon::Compass, 26.f, pal.text_muted);
            renderViewText(ctrl->tr(L"还没有插件索引", L"No plugin indexes yet"), 15.f, 500, el::Tk::kColorTextPrimary);
            renderViewText(ctrl->tr(L"添加 JSON 索引地址或 Git 仓库后，即可在此浏览和安装扩展插件。",
                                    L"Add a JSON index URL or Git repository to browse and install plugins."),
                           13.f, 400, el::Tk::kColorTextSecondary);
            el::ui::Box(el::Mod().padding(0.f, 6.f, 0.f, 0.f), [&]() {
              renderPrimaryActionBtn(pal, ctrl->tr(L"+ 添加索引源", L"+ Add index source"), false,
                                     [sources_modal_open]() mutable { sources_modal_open.set(true); });
            });
          });
      return;
    }

    el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
      el::ui::InputProps si;
      si.value = df.query; si.clearable = true; si.size = el::ControlSize::Sm;
      si.placeholder = ctrl->tr(L"搜索插件名称、作者或功能…", L"Search plugins by name, author, or description…");
      si.onChange = [df_state](std::wstring v) mutable {
        updateDiscover(df_state, [&](DiscoverFilterState& s) { s.query = std::move(v); });
      };
      el::ui::Input(si, el::Mod().growWeight(1.f));
      emitPluginBtn(ctrl->tr(L"管理索引源", L"Sources"), [sources_modal_open]() mutable { sources_modal_open.set(true); },
                    el::ui::ButtonType::Default, el::ControlSize::Sm);
      emitPluginBtn(msnap->fetching ? ctrl->tr(L"刷新中…", L"Refreshing…") : ctrl->tr(L"刷新索引", L"Refresh"),
                    [msvc]() { msvc->refreshCatalogAsync(); }, el::ui::ButtonType::Default, el::ControlSize::Sm, msnap->fetching);
    });

    std::vector<std::string> categories, labels;
    for (const auto& entry : msnap->entries) {
      for (const auto& cat : extractEntryCategories(entry)) {
        if (std::find(categories.begin(), categories.end(), cat) == categories.end()) categories.push_back(cat);
      }
      for (const auto& lb : entry.labels) {
        if (!lb.empty() && std::find(labels.begin(), labels.end(), lb) == labels.end()) labels.push_back(lb);
      }
    }
    std::string cur_src = df.source, cur_cat = df.category, cur_lbl = df.label;
    if (!cur_src.empty() && std::find(msnap->registry_urls.begin(), msnap->registry_urls.end(), cur_src) == msnap->registry_urls.end()) cur_src.clear();
    if (!cur_cat.empty() && std::find(categories.begin(), categories.end(), cur_cat) == categories.end()) cur_cat.clear();
    if (!cur_lbl.empty() && std::find(labels.begin(), labels.end(), cur_lbl) == labels.end()) cur_lbl.clear();

    el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
      el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
        for (const auto& [fkey, flbl] : std::initializer_list<std::pair<const char*, std::wstring_view>>{
                 {"all", ctrl->tr(L"全部", L"All")}, {"available", ctrl->tr(L"可安装", L"Available")}, {"installed", ctrl->tr(L"已安装", L"Installed")}}) {
          el::ui::Key(fnv1a64(std::string("mkt_flt:") + fkey), [&]() {
            renderFilterPill(flbl, df.filter == fkey, pal, [df_state, k = std::string(fkey)]() mutable {
              updateDiscover(df_state, [&](DiscoverFilterState& s) { s.filter = k; });
            });
          });
        }
      });
      el::ui::Box(el::Mod().growWeight(1.f));

      if (msnap->registry_urls.size() > 1) {
        el::ui::Key(fnv1a64("discover:src_select"), [&]() {
          std::vector<el::ui::SelectOption> opts = {{std::wstring(ctrl->tr(L"全部来源", L"All sources")), L""}};
          for (const auto& u : msnap->registry_urls) {
            std::wstring lbl = shortenRegistryLabel(u);
            for (const auto& sm : msnap->source_metas) {
              if (sm.url == u && !sm.title.empty()) { lbl = utf::utf8ToWide(sm.title); break; }
            }
            opts.push_back({std::move(lbl), utf::utf8ToWide(u)});
          }
          el::ui::SelectProps sp; sp.options = &opts; sp.value = utf::utf8ToWide(cur_src); sp.size = el::ControlSize::Sm;
          sp.onChange = [df_state](std::wstring v) mutable {
            updateDiscover(df_state, [&](DiscoverFilterState& s) { s.source = utf::wideToUtf8(v); });
          };
          el::ui::Select(sp, el::Mod().fixedWidth(170.f));
        });
      }

      static const std::vector<el::ui::SelectOption> kSortZh = {{L"默认顺序", L"default"}, {L"名称", L"name"}, {L"发布时间", L"published"}};
      static const std::vector<el::ui::SelectOption> kSortEn = {{L"Default order", L"default"}, {L"Name", L"name"}, {L"Published date", L"published"}};
      el::ui::Key(fnv1a64("discover:sort_select"), [&]() {
        el::ui::SelectProps sp; sp.options = en ? &kSortEn : &kSortZh; sp.value = utf::utf8ToWide(df.sort); sp.size = el::ControlSize::Sm;
        sp.onChange = [df_state](std::wstring v) mutable {
          const std::string next_s = utf::wideToUtf8(v);
          updateDiscover(df_state, [&](DiscoverFilterState& s) { s.sort = next_s; s.sort_asc = (next_s != "published"); });
        };
        el::ui::Select(sp, el::Mod().fixedWidth(en ? 136.f : 112.f));
      });

      el::ui::Key(fnv1a64("discover:sort_dir"), [&]() {
        renderDshTooltip(
            df.sort_asc ? ctrl->tr(L"升序（点击切换降序）", L"Ascending (click for descending)")
                        : ctrl->tr(L"降序（点击切换升序）", L"Descending (click for ascending)"),
            el::Placement::AboveCenter,
            [&]() {
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().fixedWidth(28.f).fixedHeight(28.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                  el::Color(0u), pal.bg_hover, 7.f, pal.border_card, 1.f,
                  [df_state](el::Event& ev) mutable {
                    if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                      updateDiscover(df_state, [](DiscoverFilterState& s) { s.sort_asc = !s.sort_asc; });
                      return true;
                    }
                    return false;
                  },
                  [&]() { renderDshIcon(df.sort_asc ? DshIcon::ArrowUp : DshIcon::ArrowDown, 13.f, pal.text_secondary); });
            }, {}, 250);
      });
    });

    if (!categories.empty()) {
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center).wrapItems(true), [&]() {
        renderFilterPill(ctrl->tr(L"全部分类", L"All categories"), cur_cat.empty(), pal, [df_state]() mutable {
          updateDiscover(df_state, [](DiscoverFilterState& s) { s.category.clear(); });
        });
        for (const auto& cat : categories) {
          el::ui::Key(fnv1a64("mkt_cat:" + cat), [&]() {
            renderFilterPill(utf::utf8ToWide(cat), cur_cat == cat, pal, [df_state, cat]() mutable {
              updateDiscover(df_state, [&](DiscoverFilterState& s) { s.category = cat; });
            });
          });
        }
      });
    }
    if (!labels.empty()) {
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center).wrapItems(true), [&]() {
        renderFilterPill(ctrl->tr(L"全部标签", L"All labels"), cur_lbl.empty(), pal, [df_state]() mutable {
          updateDiscover(df_state, [](DiscoverFilterState& s) { s.label.clear(); });
        });
        for (const auto& lb : labels) {
          el::ui::Key(fnv1a64("mkt_lbl:" + lb), [&]() {
            renderFilterPill(L"#" + utf::utf8ToWide(lb), cur_lbl == lb, pal, [df_state, lb]() mutable {
              updateDiscover(df_state, [&](DiscoverFilterState& s) { s.label = (s.label == lb) ? std::string{} : lb; });
            });
          });
        }
      });
    }

    if (!msnap->last_error.empty()) renderViewText(utf::utf8ToWide(msnap->last_error), 12.5f, 400, el::Tk::kColorDanger);

    // 复用已拉取的插件列表构建 O(1) 已安装 ID 集合，避免逐行加锁查询并深拷贝 PluginRuntimeInfo
    std::unordered_set<std::string_view> installed_ids;
    installed_ids.reserve(all_plugins.size());
    for (const auto& p : all_plugins) {
      installed_ids.insert(p.manifest.id);
    }

    struct MarketRowItem {
      const plugin::MarketCatalogEntry* entry = nullptr;
      bool installed = false;
      size_t raw_index = 0;
      std::wstring name_key;
      std::string pub_key;
    };
    std::vector<MarketRowItem> shown;
    for (size_t idx = 0; idx < msnap->entries.size(); ++idx) {
      const auto& entry = msnap->entries[idx];
      const bool installed = installed_ids.contains(entry.id);
      if ((df.filter == "available" && installed) || (df.filter == "installed" && !installed)) continue;
      if (!cur_src.empty() && entry.source_registry != cur_src) continue;
      if (!cur_cat.empty()) {
        const auto cats = extractEntryCategories(entry);
        if (std::find(cats.begin(), cats.end(), cur_cat) == cats.end()) continue;
      }
      if (!cur_lbl.empty() && std::find(entry.labels.begin(), entry.labels.end(), cur_lbl) == entry.labels.end()) {
        continue;
      }
      if (!df.query.empty()) {
        bool hit = containsInsensitiveW(utf::utf8ToWide(entry.name_zh), df.query) ||
                   containsInsensitiveW(utf::utf8ToWide(entry.name_en), df.query) ||
                   containsInsensitiveW(utf::utf8ToWide(entry.desc_zh), df.query) ||
                   containsInsensitiveW(utf::utf8ToWide(entry.desc_en), df.query) ||
                   containsInsensitiveW(utf::utf8ToWide(entry.author), df.query) ||
                   containsInsensitiveW(utf::utf8ToWide(entry.id), df.query);
        for (const auto& lb : entry.labels) {
          if (hit) break;
          hit = containsInsensitiveW(utf::utf8ToWide(lb), df.query);
        }
        if (!hit) continue;
      }
      const std::wstring title_w = utf::utf8ToWide(en ? entry.name_en : entry.name_zh);
      shown.push_back({&entry, installed, idx, toLowerW(title_w.empty() ? utf::utf8ToWide(entry.id) : title_w),
                       extractEntryPublishedKey(entry)});
    }

    std::stable_sort(shown.begin(), shown.end(), [&](const MarketRowItem& a, const MarketRowItem& b) {
      if (df.sort == "name") {
        if (a.name_key != b.name_key) return df.sort_asc ? (a.name_key < b.name_key) : (a.name_key > b.name_key);
        return a.raw_index < b.raw_index;
      }
      if (df.sort == "published") {
        if (a.pub_key.empty() != b.pub_key.empty()) return !a.pub_key.empty();
        if (a.pub_key != b.pub_key) return df.sort_asc ? (a.pub_key < b.pub_key) : (a.pub_key > b.pub_key);
        return a.name_key < b.name_key;
      }
      return df.sort_asc ? (a.raw_index < b.raw_index) : (a.raw_index > b.raw_index);
    });

    if (shown.empty()) {
      const bool has_filter =
          !df.query.empty() || df.filter != "all" || !cur_src.empty() || !cur_cat.empty() || !cur_lbl.empty();
      renderViewText(
          !has_filter ? ctrl->tr(L"当前索引源暂无可用插件，可点击「刷新索引」或「管理索引源」配置。",
                                 L"No plugins available in current registry. Refresh or configure sources.")
                      : ctrl->tr(L"没有匹配的插件。", L"No matching plugins."),
          13.f, 400, el::Tk::kColorTextSecondary, el::Mod().padding(0.f, 16.f));
      return;
    }

    el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
      for (const auto& item : shown) {
        const auto* entry = item.entry;
        const bool installed = item.installed;
        const std::wstring title = utf::utf8ToWide(en ? entry->name_en : entry->name_zh);
        const std::wstring desc = utf::utf8ToWide(en ? entry->desc_en : entry->desc_zh);
        const std::string ver = entry->bundle_manifest.value("version", std::string{"1.0.0"});
        const std::string icon = entry->bundle_manifest.value("icon", std::string{"puzzle"});
        std::wstring meta = (ver.starts_with("v") || ver.starts_with("V")) ? utf::utf8ToWide(ver) : (L"v" + utf::utf8ToWide(ver));
        if (!entry->author.empty()) meta += L" · " + utf::utf8ToWide(entry->author);
        if (!item.pub_key.empty()) meta += L" · " + utf::utf8ToWide(item.pub_key.substr(0, 10));

        el::ui::Key(fnv1a64("mkt:" + entry->source_registry + ":" + entry->id + "#" + std::to_string(item.raw_index)), [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fillMaxWidth().padding(10.f, 9.f).gapSize(14.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
              el::Color(0u), pal.bg_hover, 20.f, el::Color(0u), 0.f,
              el::ui::makeActivatableHandler([route, mkey = entry->source_registry + "\n" + entry->id]() mutable {
                route.set({PluginViewRoute::Kind::MarketDetail, mkey, false, "discover"});
              }),
              [&]() {
                renderPluginArtworkTile(entry->id, icon, pal, 48.f, 36.f, 16.f);
                el::ui::Column(el::Mod().growWeight(1.f).gapSize(3.f), [&]() {
                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                    renderViewText(title, 14.f, 500, el::Tk::kColorTextPrimary, {}, false, true);
                    if (!entry->compatible) {
                      renderPluginStatusTag(ctrl->tr(L"不兼容", L"Incompatible"), PluginTagTone::Warning, pal);
                    }
                  });
                  renderViewText(desc, 13.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false, true);
                  renderViewText(meta, 11.5f, 400, el::Tk::kColorTextPlaceholder);
                });
                el::ui::Box(el::Mod().alignItems(el::Align::Center), &stopRowClickBubble, [&]() {
                  const bool install_disabled = !installed && !entry->compatible;
                  emitPluginBtn(
                      installed ? ctrl->tr(L"已安装", L"Installed") : ctrl->tr(L"安装", L"Install"),
                      [ctrl, route, active_tab, confirm_install_entry, msnap, raw_idx = item.raw_index, installed]() mutable {
                        if (!msnap || raw_idx >= msnap->entries.size()) return;
                        const auto& target = msnap->entries[raw_idx];
                        if (installed) {
                          if (auto conn = ctrl->connectorsController()) conn->clearActivationPrompt();
                          active_tab.set("installed");
                          route.set({PluginViewRoute::Kind::PackageDetail, target.id, false, "discover"});
                        } else if (target.compatible) {
                          confirm_install_entry.set(target);
                        }
                      },
                      installed ? el::ui::ButtonType::Text : el::ui::ButtonType::Default,
                      el::ControlSize::Sm, install_disabled);
                });
              },
              pal.bg_active, true);
        });
      }
    });
  });
}

// 窄屏详情顶部返回栏：左右 20px 页面边距、返回按钮 44px 触控高度，点击后回到插件列表
void renderPluginWorkspaceMobileBar(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal,
                                    el::State<bool> mobile_detail, PluginWorkspaceFocusRefs* focus_refs) {
  el::EmitSpec bar;
  bar.kind = el::ComponentKind::Box;
  bar.layout = el::LayoutKind::Column;
  bar.hitTestable = false;
  el::Emit(bar, el::Mod().fillMaxWidth().background(pal.bg_canvas), [&]() {
    el::ui::Row(el::Mod().fillMaxWidth().padding(12.f, 8.f, 20.f, 8.f), [&]() {
      el::ui::Key(pluginWorkspaceHash("plugins_mobile_back"), [&]() {
        el::EmitSpec wrap;
        wrap.kind = el::ComponentKind::Box;
        wrap.layout = el::LayoutKind::Stack;
        wrap.hitTestable = false;
        const el::NodeRef wrap_ref = el::Emit(wrap, el::Mod(), [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fixedHeight(44.f).padding(8.f, 0.f).gapSize(6.f).alignItems(el::Align::Center)
                  .cursorShape(el::CursorShape::Hand),
              el::Color(0u), pal.bg_hover, 9.f, el::Color(0u), 0.f,
              el::ui::makeActivatableHandler([mobile_detail]() mutable { mobile_detail.set(false); }),
              [&]() {
                renderDshIcon(DshIcon::ChevronLeft, 18.f, pal.text_primary);
                renderPluginWorkspaceText(ctrl->tr(L"返回插件列表", L"Back to plugins"), 13.f, 400,
                                          el::Tk::kColorTextPrimary);
              },
              pal.bg_active, true);
        });
        if (focus_refs) focus_refs->back_button = wrap_ref;
      });
    });
    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
  });
}

}  // namespace

void renderPluginsCenter(const std::shared_ptr<AppController>& ctrl, el::State<double> last_drag_click) {
  (void)last_drag_click;
  const DshPalette pal = dshPalette(ctrl->isDarkTheme());
  const auto conn = ctrl->connectorsController();
  const bool show_connectors_tab = ctrl->pluginManager().isActive("connectors");
  const bool show_market_tab = ctrl->pluginManager().isActive("plugin-market");


  const auto third_party_tabs = collectPluginsContributedTabItems(ctrl->isEnglish());
  std::vector<std::string> third_party_tab_keys;
  for (const auto& t : third_party_tabs) third_party_tab_keys.push_back(t.first);
  auto route = el::ui::UseState(initialPluginWorkspaceRouteForSelection(ctrl->pluginWorkspaceSelection()));
  auto active_tab = el::ui::UseState(resolvePluginWorkspaceTab(ctrl->pluginWorkspaceTab(), show_market_tab, third_party_tab_keys));
  auto expanded_groups = el::ui::UseState(std::vector<std::string>{});
  auto selected_key = el::ui::UseState(ctrl->pluginWorkspaceSelection());
  auto workspace_search = el::ui::UseState(ctrl->pluginWorkspaceSearch());
  auto header_scroll_y = el::ui::UseState<float>(0.f);
  auto install_modal_open = el::ui::UseState(false);
  auto sources_modal_open = el::ui::UseState(false);
  auto confirm_uninstall_id = el::ui::UseState(std::string{});
  auto last_uninstall_official = el::ui::UseState(false);
  auto confirm_install_entry = el::ui::UseState(std::optional<plugin::MarketCatalogEntry>{});
  auto discover_filter = el::ui::UseState(DiscoverFilterState{});
  // 页面窄屏（<768px）单栏：列表与详情互斥显示，详情顶部提供返回列表按钮
  const bool compact_page = (el::currentWindow() ? el::currentWindow()->size().w : 1440.f) < 768.f;
  auto mobile_detail = el::ui::UseState(false);
  auto mobile_view_seen = el::ui::UseState(std::string{});
  auto mobile_detail_seen = el::ui::UseState(false);
  auto workspace_focus_refs = el::ui::UseMemo<std::shared_ptr<PluginWorkspaceFocusRefs>>(
      0x504C5547u, []() { return std::make_shared<PluginWorkspaceFocusRefs>(); });

  // 进入插件页时检测外部 cordis.patch.yml 变更并刷新空闲连接器账号态；离开插件主面板时清理局部瞬态弹窗并归还预览图共享预算
  el::ui::UseEffectCleanup(0u, [weak_conn = std::weak_ptr<ConnectorsController>(conn)]() {
    if (auto c = weak_conn.lock()) {
      c->checkExternalPatchReload();
      c->refreshAllIdleAccounts();
    }
    return [weak_conn]() {
      if (auto c = weak_conn.lock()) c->onLeavePluginsPage();
      releaseAllConnectorPreviewImages();
    };
  });

  // 统一进入插件详情页入口：先清激活引导弹窗，打开官方连接器详情时顺带刷新空闲账号态
  auto openPackageDetail = [ctrl, route, conn, selected_key](std::string pid, bool from_more, std::string return_tab) mutable {
    if (conn) {
      conn->clearActivationPrompt();
      const auto info = ctrl->pluginManager().getPluginInfo(pid);
      if (info.has_value() && info->manifest.official_connector) conn->refreshAllIdleAccounts();
    }
    selected_key.set(pluginWorkspacePackageSelectionKey(pid));
    route.set({PluginViewRoute::Kind::PackageDetail, std::move(pid), from_more, std::move(return_tab)});
  };

  // 响应外部深链聚焦（支持实验性列表、连接器分区、发现页及官方连接器预览/详情直达）
  if (const std::string focus_id = ctrl->consumePendingFocusPluginId(); !focus_id.empty()) {
    header_scroll_y.set(0.f);
    if (focus_id == "__more__") {
      active_tab.set("installed");
      selected_key.set("");
      route.set({PluginViewRoute::Kind::More, {}, false, {}});
    } else if (focus_id == "__discover__" && show_market_tab) {
      active_tab.set("discover");
      selected_key.set("");
      route.set({PluginViewRoute::Kind::List, {}, false, {}});
    } else if (focus_id == "__connectors__" && show_connectors_tab) {
      active_tab.set("installed");
      selected_key.set(pluginWorkspaceConnectorsSectionKey());
      route.set({PluginViewRoute::Kind::List, {}, false, {}});
    } else {
      const auto info = ctrl->pluginManager().getPluginInfo(focus_id);
      if (info.has_value() && !info->manifest.hidden_from_manager) {
        if (info->manifest.official_connector && !info->installed) {
          active_tab.set("installed");
          selected_key.set(show_connectors_tab ? pluginWorkspaceConnectorSelectionKey(focus_id) : std::string{});
          route.set({PluginViewRoute::Kind::List, {}, false, {}});
        } else {
          active_tab.set("installed");
          openPackageDetail(focus_id, false, {});
        }
      } else {
        active_tab.set("installed");
        selected_key.set("");
        route.set({PluginViewRoute::Kind::List, {}, false, {}});
      }
    }
  }

  const auto all_plugins = ctrl->pluginManager().listPlugins();
  PluginViewRoute cur_route = route.get();
  std::string cur_tab = active_tab.get();

  // 详情页与子组件详情页存活校验：已卸载、隐藏管理入口或未安装的官方连接器立即安全回退至列表页
  const plugin::PluginRuntimeInfo* open_pkg = nullptr;
  if (cur_route.kind == PluginViewRoute::Kind::PackageDetail ||
      cur_route.kind == PluginViewRoute::Kind::RowDetail) {
    for (const auto& p : all_plugins) {
      if (p.manifest.id == cur_route.target_id && !p.manifest.hidden_from_manager &&
          (!p.manifest.official_connector || p.installed)) {
        open_pkg = &p;
        break;
      }
    }
    if (!open_pkg) {
      if ((cur_route.return_tab == "connectors" && show_connectors_tab) ||
          (cur_route.return_tab == "discover" && show_market_tab)) {
        active_tab.set(cur_route.return_tab);
        cur_tab = cur_route.return_tab;
      }
      route.set({PluginViewRoute::Kind::List, {}, false, {}, {}});
      cur_route = {PluginViewRoute::Kind::List, {}, false, {}, {}};
    }
  }

  // 标签页停用或旧「连接器」页返回：连接器并入已安装工作区后，回退到已安装标签并恢复 Connectors 分区；发现停用回退已安装。
  if (active_tab.peek() == "connectors") {
    active_tab.set("installed");
    header_scroll_y.set(0.f);
    selected_key.set(show_connectors_tab ? pluginWorkspaceConnectorsSectionKey() : std::string{});
    const auto k = route.peek().kind;
    if (k == PluginViewRoute::Kind::ConnectorPreview || k == PluginViewRoute::Kind::CustomServerDetail) {
      route.set({PluginViewRoute::Kind::List, {}, false, {}});
    }
  } else {
    const std::string resolved_tab = resolvePluginWorkspaceTab(active_tab.peek(), show_market_tab, third_party_tab_keys);
    if (resolved_tab != active_tab.peek()) {
      active_tab.set(resolved_tab);
      header_scroll_y.set(0.f);
      const auto k = route.peek().kind;
      if (k == PluginViewRoute::Kind::MarketDetail || k == PluginViewRoute::Kind::ConnectorPreview) {
        route.set({PluginViewRoute::Kind::List, {}, false, {}});
      }
    }
  }

  cur_tab = active_tab.get();
  cur_route = route.get();
  const bool on_installed = (cur_tab == "installed");

  // 已安装工作区：从当前清单构建分组，按当前路由同步/校验选择键；条目被移除或不可用时回到欢迎空态。
  std::vector<PluginWorkspaceGroup> workspace_groups;
  if (on_installed) {
    if (cur_route.kind != PluginViewRoute::Kind::More) {
      workspace_groups = buildPluginWorkspaceGroups(ctrl, all_plugins, show_connectors_tab);
    }
    std::vector<std::string> available_keys;
    for (const auto& g : workspace_groups) {
      for (const auto& e : g.entries) available_keys.push_back(e.key);
    }
    if (cur_route.kind == PluginViewRoute::Kind::PackageDetail || cur_route.kind == PluginViewRoute::Kind::RowDetail) {
      // 从「更多」进入的未固定可选插件不在左侧分组中，不强制选中；返回时由 More 路由清理选择。
      if (cur_route.kind == PluginViewRoute::Kind::PackageDetail && cur_route.from_more) selected_key.set("");
      else if (show_connectors_tab && open_pkg && open_pkg->manifest.official_connector) selected_key.set(pluginWorkspaceConnectorSelectionKey(cur_route.target_id));
      else selected_key.set(pluginWorkspacePackageSelectionKey(cur_route.target_id));
    } else if (cur_route.kind == PluginViewRoute::Kind::ConnectorPreview) {
      selected_key.set(pluginWorkspaceConnectorSelectionKey(cur_route.target_id));
    } else if (cur_route.kind == PluginViewRoute::Kind::CustomServerDetail && !cur_route.target_id.empty()) {
      selected_key.set(pluginWorkspaceCustomSelectionKey(cur_route.target_id));
    } else if (cur_route.kind == PluginViewRoute::Kind::List) {
      std::string sel = selected_key.peek();
      // 官方连接器从完整配置详情返回时规范回连接器分区详情键
      if (show_connectors_tab && sel.starts_with(kPluginWorkspaceSelectionPackagePrefix)) {
        const auto info = ctrl->pluginManager().getPluginInfo(pluginWorkspaceKeyTarget(sel, kPluginWorkspaceSelectionPackagePrefix));
        if (info.has_value() && info->manifest.official_connector) sel = pluginWorkspaceConnectorSelectionKey(info->manifest.id);
      }
      if (!pluginWorkspaceSelectionIsSection(sel) && !pluginWorkspaceSelectionIsConnectorDetail(sel)) sel.clear();
      selected_key.set(std::move(sel));
    } else if (cur_route.kind == PluginViewRoute::Kind::More) {
      selected_key.set("");
    }

    const bool skip_validation = cur_route.kind == PluginViewRoute::Kind::CustomServerDetail && cur_route.target_id.empty();
    const std::string current_selection = selected_key.get();
    const std::string resolved_selection =
        resolvePluginWorkspaceSelection(current_selection, available_keys, show_connectors_tab);
    if (!skip_validation && resolved_selection != current_selection) {
      selected_key.set(resolved_selection);
      if (cur_route.kind != PluginViewRoute::Kind::List) {
        route.set(cur_route = {PluginViewRoute::Kind::List, {}, false, {}});
      }
    }
  }

  // 选中条目/路由变化时同步窄屏视图：进入详情则显示详情，回到列表/空态则显示列表。
  // 返回按钮不改路由与选中键，因此不会被这里重新打开详情。
  if (on_installed) {
    const bool detail_view_active =
        cur_route.kind == PluginViewRoute::Kind::PackageDetail ||
        cur_route.kind == PluginViewRoute::Kind::RowDetail ||
        (cur_route.kind == PluginViewRoute::Kind::List &&
         (pluginWorkspaceSelectionIsConnectorDetail(selected_key.get()) ||
          pluginWorkspaceSelectionIsSection(selected_key.get())));
    const std::string view_key = std::to_string(static_cast<int>(cur_route.kind)) + ":" + cur_route.target_id + ":" +
                                 cur_route.row_id + ":" + selected_key.get();
    if (mobile_view_seen.peek() != view_key) {
      mobile_view_seen.mutate() = view_key;
      mobile_detail.mutate() = detail_view_active;
    }
  }
  // 窄屏进入详情聚焦返回按钮、回到列表聚焦当前条目，避免焦点留在已隐藏的子树里
  const bool detail_pane_visible = !compact_page || mobile_detail.get();
  if (mobile_detail_seen.peek() != detail_pane_visible) {
    mobile_detail_seen.mutate() = detail_pane_visible;
    if (compact_page) {
      el::postDelayed(0.0, [detail_pane_visible, workspace_focus_refs]() {
        const el::NodeRef target = detail_pane_visible
                                       ? workspace_focus_refs->back_button
                                       : (workspace_focus_refs->selected_entry.valid()
                                              ? workspace_focus_refs->selected_entry
                                              : workspace_focus_refs->first_entry);
        if (target.valid()) el::focusFirstIn(target, false);
      });
    }
  }

  // 跨页面保留标签页、选中条目与搜索词。
  if (ctrl->pluginWorkspaceTab() != cur_tab) ctrl->setPluginWorkspaceTab(cur_tab);
  if (ctrl->pluginWorkspaceSelection() != selected_key.get()) ctrl->setPluginWorkspaceSelection(selected_key.get());
  if (ctrl->pluginWorkspaceSearch() != workspace_search.get()) ctrl->setPluginWorkspaceSearch(workspace_search.get());

  // 滚动容器按路由键切换时重置顶栏分隔线状态（仅滚动容器相同的滚动过程保留）。
  el::ui::UseEffect(pluginWorkspaceHash("plugins_header_reset:" + std::to_string(static_cast<int>(cur_route.kind)) +
                                       ":" + cur_tab + ":" + cur_route.target_id + ":" + cur_route.row_id),
                    [header_scroll_y, cur_route, cur_tab]() {
                      if (header_scroll_y.valid() && header_scroll_y.peek() != 0.f) header_scroll_y.set(0.f);
                    });

  // 离开含预览图页面时立即释放 2× PNG 缓存，保护 ImageStore 32 MiB 共享预算
  const bool conn_detail_preview = on_installed && selected_key.get().starts_with(kPluginWorkspaceSelectionConnectorPrefix) &&
      hasConnectorPreviewImage(pluginWorkspaceKeyTarget(selected_key.get(), kPluginWorkspaceSelectionConnectorPrefix));
  const bool preview_route_active = (cur_route.kind == PluginViewRoute::Kind::ConnectorPreview || conn_detail_preview ||
      (cur_route.kind == PluginViewRoute::Kind::PackageDetail && open_pkg && hasConnectorPreviewImage(open_pkg->manifest.id)));
  el::ui::UseEffect(preview_route_active ? 1u : 0u, [preview_route_active]() {
    if (!preview_route_active) releaseAllConnectorPreviewImages();
  });

  auto backToConnectorsList = [route, active_tab, selected_key, show_connectors_tab]() mutable {
    if (active_tab.valid()) active_tab.set("installed");
    selected_key.set(show_connectors_tab ? pluginWorkspaceConnectorsSectionKey() : std::string{});
    if (route.valid()) route.set({PluginViewRoute::Kind::List, {}, false, {}});
  };
  auto select_overview_key = [route, selected_key](const std::string& key) mutable {
    selected_key.set(key); route.set({PluginViewRoute::Kind::List, {}, false, {}});
  };
  auto select_connector_overview = [select_overview_key](const std::string& id) mutable {
    select_overview_key(pluginWorkspaceConnectorSelectionKey(id));
  };

  PluginWorkspaceNavCallbacks nav_callbacks;
  nav_callbacks.on_select = [openPackageDetail, route, selected_key](const PluginWorkspaceEntry& entry) mutable {
    // Connectors 分区条目点击进入右侧统一 section 详情；其余已安装包进入原插件详情页
    if (pluginWorkspaceSelectionIsConnectorDetail(entry.key)) {
      selected_key.set(entry.key);
      route.set({PluginViewRoute::Kind::List, {}, false, {}});
    } else if (entry.key.starts_with(kPluginWorkspaceSelectionPackagePrefix)) {
      openPackageDetail(pluginWorkspaceKeyTarget(entry.key, kPluginWorkspaceSelectionPackagePrefix), false, {});
    }
  };
  nav_callbacks.on_open_more = [route, selected_key]() mutable {
    selected_key.set("");
    route.set({PluginViewRoute::Kind::More, {}, false, {}});
  };
  nav_callbacks.on_add_custom_server = [route, selected_key]() mutable {
    selected_key.set("");
    route.set({PluginViewRoute::Kind::CustomServerDetail, {}, false, "connectors"});
  };
  nav_callbacks.on_import_connectors = [ctrl]() { ctrl->setMcpImportModalOpen(true); };
  // 分组展开态仅存视图内存，不写配置或磁盘
  nav_callbacks.is_group_expanded = [expanded_groups](const std::string& gid) {
    const auto& v = expanded_groups.peek(); return std::find(v.begin(), v.end(), gid) != v.end();
  };
  nav_callbacks.on_toggle_group = [expanded_groups](const std::string& gid) mutable {
    auto v = expanded_groups.peek(); const auto it = std::find(v.begin(), v.end(), gid);
    if (it == v.end()) v.push_back(gid); else v.erase(it); expanded_groups.set(std::move(v));
  };

  auto render_routed_content = [&]() {
    // 发现标签页（含市场条目详情）优先于暂存的已安装视图；切回已安装时保留原选择/路由。
    if (cur_tab != "installed") {
      if (cur_route.kind == PluginViewRoute::Kind::MarketDetail && show_market_tab) {
        if (auto msvc = ctrl->pluginManager().services().get<plugin::PluginMarketService>()) {
          const auto msnap = msvc->snapshot();
          const size_t sep = cur_route.target_id.find('\n');
          const std::string want_src = (sep != std::string::npos) ? cur_route.target_id.substr(0, sep) : "";
          const std::string want_id = (sep != std::string::npos) ? cur_route.target_id.substr(sep + 1) : cur_route.target_id;
          for (const auto& entry : msnap->entries) {
            if (entry.id == want_id && (want_src.empty() || entry.source_registry == want_src)) {
              el::ui::Key(fnv1a64("plugins_route:mkt_detail"), [&]() {
                renderMarketEntryDetailPage(ctrl, entry, pal, route, active_tab, confirm_install_entry);
              });
              return;
            }
          }
        }
        route.set({PluginViewRoute::Kind::List, {}, false, {}});
        return;
      }
      if (cur_tab == "discover" && show_market_tab) {
        el::ui::Key(fnv1a64("plugins_route:discover"), [&]() {
          renderDiscoverTab(ctrl, all_plugins, pal, route, active_tab, discover_filter, confirm_install_entry, sources_modal_open);
        });
      }
      return;
    }
    if (cur_route.kind == PluginViewRoute::Kind::RowDetail && open_pkg) {
      el::ui::Key(fnv1a64("plugins_route:row_detail:" + open_pkg->manifest.id + ":" + cur_route.row_id), [&]() {
        renderPluginRowDetailPage(ctrl, *open_pkg, cur_route.row_id, pal, route, active_tab);
      });
      return;
    }
    if (cur_route.kind == PluginViewRoute::Kind::PackageDetail && open_pkg) {
      el::ui::Key(fnv1a64("plugins_route:pkg_detail"), [&]() {
        renderPluginDetailPage(ctrl, *open_pkg, pal, route, active_tab, confirm_uninstall_id);
      });
      return;
    }
    if (cur_route.kind == PluginViewRoute::Kind::ConnectorPreview) {
      el::ui::Key(fnv1a64("plugins_route:conn_preview"), [&]() {
        renderConnectorPreviewPage(
            ctrl, conn, cur_route.target_id, pal, backToConnectorsList,
            [openPackageDetail](const std::string& id) mutable { openPackageDetail(id, false, "connectors"); });
      });
      return;
    }
    if (cur_route.kind == PluginViewRoute::Kind::CustomServerDetail) {
      el::ui::Key(fnv1a64("plugins_route:custom_mcp_detail"), [&]() {
        renderCustomMcpServerDetailPage(ctrl, conn, cur_route.target_id, pal, [backToConnectorsList, route, selected_key, tid = cur_route.target_id]() mutable {
          backToConnectorsList();
          if (!tid.empty()) selected_key.set(pluginWorkspaceCustomSelectionKey(tid));
          route.set({PluginViewRoute::Kind::List, {}, false, {}});
        });
      });
      return;
    }
    if (on_installed && cur_route.kind == PluginViewRoute::Kind::More) {
      el::ui::Key(fnv1a64("plugins_route:more"), [&]() {
        std::vector<const plugin::PluginRuntimeInfo*> all_exps;
        for (const auto& p : all_plugins) if (plugin::isOptionalPluginListed(p)) all_exps.push_back(&p);
        std::stable_sort(all_exps.begin(), all_exps.end(), [](const auto* a, const auto* b) {
          return pluginOptionalPluginRank(a->manifest.id) < pluginOptionalPluginRank(b->manifest.id);
        });
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
          for (const auto* p : all_exps) {
            renderPluginListCard(ctrl, *p, pal, true,
                                 [openPackageDetail, pid = p->manifest.id]() mutable { openPackageDetail(pid, true, {}); });
          }
        });
      });
      return;
    }
    if (on_installed && pluginWorkspaceSelectionIsConnectorDetail(selected_key.get())) {
      el::ui::Key(fnv1a64("plugins_route:conn_section_detail"), [&]() {
        renderConnectorWorkspaceDetail(
            ctrl, conn, selected_key.get(), pal,
            [openPackageDetail](const std::string& id) mutable { openPackageDetail(id, false, {}); },
            [route, selected_key](const std::string& row_id) mutable {
              selected_key.set(pluginWorkspaceCustomSelectionKey(row_id));
              route.set({PluginViewRoute::Kind::CustomServerDetail, row_id, false, {}});
            }, backToConnectorsList);
      });
      return;
    }
    if (on_installed && show_connectors_tab && pluginWorkspaceSelectionIsSection(selected_key.get())) {
      el::ui::Key(fnv1a64("plugins_route:connectors"), [&]() {
        renderConnectorsTabView(
            ctrl, conn, pal,
            select_connector_overview, select_connector_overview,
            [select_overview_key](const std::string& row_id) mutable {
              select_overview_key(pluginWorkspaceCustomSelectionKey(row_id));
            },
            [route, selected_key]() mutable {
              selected_key.set("");
              route.set({PluginViewRoute::Kind::CustomServerDetail, {}, false, "connectors"});
            },
            [ctrl]() { ctrl->setMcpImportModalOpen(true); });
      });
      return;
    }
    if (on_installed) {
      el::ui::Key(fnv1a64("plugins_route:welcome"), [&]() { renderPluginWorkspaceWelcome(ctrl, pal); });
    }
  };

  const bool workspace_mode = on_installed && cur_route.kind != PluginViewRoute::Kind::More;
  const bool show_header = !(on_installed && cur_route.kind == PluginViewRoute::Kind::More);
  const std::string route_tail = ":" + std::to_string(static_cast<int>(cur_route.kind)) + ":" + cur_route.target_id + ":" + cur_route.row_id;
  const std::string scroll_key = workspace_mode ? ("plugins_scroll:workspace:" + cur_tab + ":" + (selected_key.get().empty() ? std::string{"welcome"} : selected_key.get()) + route_tail) : (cur_route.kind == PluginViewRoute::Kind::List ? ("plugins_scroll:list:" + cur_tab) : ("plugins_scroll:sub" + route_tail));

  el::ui::Column(el::Mod().fillMaxHeight().growWeight(1.f).background(pal.bg_canvas).clipContent(), [&]() {
    if (show_header) {
      el::ui::Key(fnv1a64("plugins_route:header"), [&]() {
        PluginsHeaderBarProps hp;
        hp.title = ctrl->tr(L"插件", L"Plugins"); hp.active_tab = cur_tab;
        hp.intro = ctrl->tr(L"安装、启用和配置插件", L"Install, enable, and configure plugins");
        hp.intro_tooltip = ctrl->tr(L"在这里配置官方插件，安装、管理和配置其他插件。", L"Configure official plugins, and install, manage, and configure other plugins.");
        hp.scroll_y = header_scroll_y.get();
        hp.show_connectors_tab = show_connectors_tab; hp.show_market_tab = show_market_tab;
        hp.third_party_tabs = third_party_tabs; hp.refreshing = ctrl->isRefreshingPlugins();
        hp.has_active_install_task = (conn && conn->isInstallPending()) || ctrl->isExternalPluginInstalling();
    hp.creator_available = agent::AgentPresetRegistry::shared().isHealthySelectable("ptc", ctrl->config().show_code_work_view);
        hp.on_tab_change = [active_tab, route, header_scroll_y, selected_key](const std::string& next_tab) mutable {
          active_tab.set(next_tab);
          header_scroll_y.set(0.f);
          // 第三方标签独立于已安装子路由；从市场详情切回已安装时恢复已记住的已安装选择。
          if (next_tab != "installed" && next_tab != "discover" && route.peek().kind != PluginViewRoute::Kind::MarketDetail) {
            route.set({PluginViewRoute::Kind::List, {}, false, {}});
          } else if (next_tab == "installed" && route.peek().kind == PluginViewRoute::Kind::MarketDetail) {
            route.set(initialPluginWorkspaceRouteForSelection(selected_key.peek()));
          }
        };
        hp.on_refresh = [ctrl]() { ctrl->refreshPluginsUi(); };
        hp.on_open_add_modal = [conn, install_modal_open]() mutable {
          if (conn && conn->isInstallPending()) conn->reopenInstallWizard();
          else install_modal_open.set(true);
        };
        hp.on_create_plugin = [ctrl]() { ctrl->startCreatePluginDraft(); };
        hp.on_open_surface = [ctrl]() { ctrl->navigateMainPage(MainPage::PluginPage, "__surface__"); };
        renderPluginsHeaderBar(ctrl, hp, pal);
      });
    }

    if (on_installed && cur_route.kind == PluginViewRoute::Kind::More) {
      el::ui::Key(fnv1a64("plugins_more_topbar"), [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().padding(24.f, 24.f, 24.f, 8.f), [&]() {
          renderCenteredColumn(ctrl, 960.f, 48.f, 0.f, [&]() {
            el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
              renderSmallIconBtn(28.f, [&]() { renderDshIcon(DshIcon::ChevronLeft, 18.f, pal.text_secondary); },
                                 [route, selected_key]() mutable {
                                   selected_key.set("");
                                   route.set({PluginViewRoute::Kind::List, {}, false, {}});
                                 }, false, 8.f);
              renderViewText(ctrl->tr(L"实验性插件", L"Experimental plugins"), 20.f, 500, el::Tk::kColorTextPrimary);
            });
          });
        });
      });
    }

    if (!on_installed && cur_tab != "discover") {
      el::ui::Key(pluginWorkspaceHash("plugins_third_party_tab:" + cur_tab), [&]() {
        renderPluginWorkspaceThirdPartyTab(ctrl, pluginWorkspaceThirdPartyTabId(cur_tab), pal);
      });
    } else if (workspace_mode) {
      const bool show_detail_pane = !compact_page || mobile_detail.get();
      const float sidebar_w = ctrl->pluginWorkspaceSidebarWidth();
      const float right_pane_w =
          std::max(1.f, resolveCenterPaneWidth(ctrl) - (compact_page ? 0.f : sidebar_w) - 0.5f);
      const float hpad = (compact_page || right_pane_w < 560.f) ? 20.f : kPluginWorkspaceDetailPaddingX;
      const float top_pad = compact_page ? 20.f : kPluginWorkspaceDetailPaddingTop;
      const float content_w = std::min(kPluginWorkspaceContentMaxWidth, std::max(120.f, right_pane_w - 2.f * hpad));
      el::ui::Stack(el::Mod().fillMaxWidth().growWeight(1.f).clipContent(), [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().growWeight(1.f).clipContent(), [&]() {
          // 窄屏单栏：列表与详情互斥显示；隐藏侧零宽裁剪 + inert 保持挂载，保留搜索、分组展开与滚动位置
          const bool sidebar_visible = !compact_page || !mobile_detail.get();
          el::EmitSpec side_spec;
          side_spec.kind = el::ComponentKind::Box;
          side_spec.layout = el::LayoutKind::Column;
          side_spec.hitTestable = sidebar_visible;
          side_spec.inert = !sidebar_visible;
          el::Modifier side_mod = sidebar_visible
              ? (compact_page ? el::Mod().growWeight(1.f).fillMaxHeight()
                              : el::Mod().fixedWidth(sidebar_w).fillMaxHeight())
              : el::Mod().fixedWidth(0.f).fillMaxHeight().clipContent().opacity(0.f);
          el::Emit(side_spec, std::move(side_mod), [&]() {
            el::ui::Key(pluginWorkspaceHash("plugins_workspace:sidebar"), [&]() {
              renderPluginWorkspaceSidebar(
                  ctrl, workspace_groups, workspace_search.get(), selected_key.get(), pal,
                  [workspace_search, ctrl](std::wstring value) {
                    workspace_search.set(std::move(value));
                    ctrl->setPluginWorkspaceSearch(workspace_search.peek());
                  },
                  nav_callbacks, compact_page, workspace_focus_refs.get());
            });
          });
          if (!compact_page) {
            el::ui::Box(el::Mod().fixedWidth(0.5f).fillMaxHeight().background(pal.border_hairline));
          }
          el::EmitSpec detail_spec;
          detail_spec.kind = el::ComponentKind::Box;
          detail_spec.layout = el::LayoutKind::Column;
          detail_spec.hitTestable = show_detail_pane;
          detail_spec.inert = !show_detail_pane;
          el::Modifier detail_mod = show_detail_pane
              ? el::Mod().growWeight(1.f).fillMaxHeight()
              : el::Mod().fixedWidth(0.f).fillMaxHeight().clipContent().opacity(0.f);
          el::Emit(detail_spec, std::move(detail_mod), [&]() {
            if (compact_page) renderPluginWorkspaceMobileBar(ctrl, pal, mobile_detail, workspace_focus_refs.get());
            el::ui::Key(pluginWorkspaceHash(scroll_key), [&]() {
              el::ui::ScrollProps sp;
              sp.onOffsetObserved = [header_scroll_y](float raw_offset) mutable {
                if (!header_scroll_y.valid()) return;
                const float next = pluginWorkspaceHeaderDividerVisible(raw_offset) ? 1.f : 0.f;
                if (next != header_scroll_y.peek()) header_scroll_y.set(next);
              };
              el::ui::Scroll(std::move(sp), el::Mod().fillMaxWidth().growWeight(1.f), [&]() {
                el::ui::Column(el::Mod().fillMaxWidth().padding(hpad, top_pad, hpad,
                                                      kPluginWorkspaceDetailPaddingBottom),
                               [&]() {
                  el::ui::Column(el::Mod().fillMaxWidth().alignItems(el::Align::Center), [&]() {
                    el::ui::Column(el::Mod().fillMaxWidth().maxSize(content_w, el::kInfinity).gapSize(28.f), [&]() {
                      render_routed_content();
                    });
                  });
                });
              });
            });
          });
        });
        // 覆盖在侧栏右缘的 10px 跨骑拖拽热区（仅桌面双栏）：支持指针拖动与键盘（←/→ 16px、Home/End）调宽
        if (!compact_page) {
          el::EmitSpec handle_layer;
          handle_layer.kind = el::ComponentKind::Box;
          handle_layer.layout = el::LayoutKind::Row;
          handle_layer.hitTestable = false;
          el::EmitSpec spacer;
          spacer.kind = el::ComponentKind::Box;
          spacer.layout = el::LayoutKind::Leaf;
          spacer.hitTestable = false;
          spacer.inert = true;
          el::Emit(handle_layer, el::Mod().fillMaxSize(), [&]() {
            el::Emit(spacer, el::Mod().fixedWidth(std::max(0.f, sidebar_w - 5.f)).fillMaxHeight());
            renderVerticalDragSplitter(pal, false, sidebar_w, false,
                                       [ctrl](float w) { ctrl->setPluginWorkspaceSidebarWidth(w); },
                                       false, 10.f, 0.f, true,
                                       kPluginWorkspaceSidebarMinWidth, kPluginWorkspaceSidebarMaxWidth);
          });
        }
      });
    } else {
      el::ui::Key(pluginWorkspaceHash(scroll_key), [&]() {
        const float scroll_top_pad = (cur_route.kind == PluginViewRoute::Kind::List) ? 20.f : 28.f;
        el::ui::ScrollProps sp;
        sp.onOffsetObserved = [header_scroll_y](float raw_offset) mutable {
          if (!header_scroll_y.valid()) return;
          const float next = pluginWorkspaceHeaderDividerVisible(raw_offset) ? 1.f : 0.f;
          if (next != header_scroll_y.peek()) header_scroll_y.set(next);
        };
        el::ui::Scroll(std::move(sp), el::Mod().fillMaxWidth().growWeight(1.f), [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().padding(24.f, scroll_top_pad, 24.f, 48.f), [&]() {
            renderCenteredColumn(ctrl, 960.f, 48.f, 28.f, [&]() { render_routed_content(); });
          });
        });
      });
    }

    // 统一挂载弹窗（独立 Key 隔离）
    el::ui::Key(fnv1a64("host_install_modal"), [&]() { renderPluginInstallModal(ctrl, pal, install_modal_open, route, active_tab); });
    el::ui::Key(fnv1a64("host_official_install_modal"), [&]() { renderOfficialConnectorInstallModal(ctrl, conn, pal); });
    el::ui::Key(fnv1a64("host_market_sources_modal"), [&]() { renderMarketSourcesModal(ctrl, pal, sources_modal_open); });
    el::ui::Key(fnv1a64("host_market_confirm_modal"), [&]() { renderMarketInstallConfirmModal(ctrl, pal, confirm_install_entry); });

    // 卸载弹窗分流：记住最近待卸载归属，避免关闭弹窗瞬间切换组件打断退场动画
    if (const std::string uninstall_pid = confirm_uninstall_id.get(); !uninstall_pid.empty()) {
      bool is_off = false;
      for (const auto& p : all_plugins) {
        if (p.manifest.id == uninstall_pid) {
          is_off = p.manifest.official_connector;
          break;
        }
      }
      if (last_uninstall_official.peek() != is_off) last_uninstall_official.mutate() = is_off;
    }
    el::ui::Key(fnv1a64("host_uninstall_modal"), [&]() {
      if (last_uninstall_official.peek()) {
        renderOfficialConnectorUninstallModal(
            ctrl, conn, pal, confirm_uninstall_id,
            [route, active_tab, show_connectors_tab, cur_route](const std::string&) mutable {
              if (!active_tab.valid() || !route.valid()) return;
              if (cur_route.return_tab == "connectors" && show_connectors_tab) active_tab.set("connectors");
              route.set({PluginViewRoute::Kind::List, {}, false, {}});
            });
      } else {
        renderPluginUninstallModal(ctrl, pal, confirm_uninstall_id, route);
      }
    });

    el::ui::Key(fnv1a64("host_connector_account_modals"), [&]() {
      renderConnectorActivationAndConfirmModals(
          ctrl, conn, pal,
          [openPackageDetail, active_tab](const std::string& pid) mutable { openPackageDetail(pid, false, active_tab.peek()); });
    });

    // React 座位：插件列表条目与条目控件（plugins.tab 已接入顶部分段标签，不在底部重复渲染）
    if (cur_tab == "installed") ctrl->uiPluginHost().renderSeat(pal, "plugins.item,plugins.item.control", 36.f);
  });
}

}  // namespace dsh::ui
