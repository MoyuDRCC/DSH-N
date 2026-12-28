#include "ui/views/plugins/connectors_tab_view.h"

#include "base/utf.h"
#include "el/widgets/interaction.h"
#include "plugin/builtins/official_connectors_catalog.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/plugins/connector_preview_image.h"
#include "ui/views/plugins/custom_mcp_views.h"
#include "ui/views/plugins/plugins_views.h"
#include "ui/widgets/dsh_tooltip.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <utility>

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

void renderTabText(std::wstring_view text,
                   float size,
                   float line_h,
                   int weight,
                   el::TokenId color_tok,
                   el::Modifier mod = {},
                   bool single_line = false) {
  el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
  f.size = size;
  f.lineHeight = line_h;
  f.weight = weight;
  el::ui::TextProps tp{text, el::Tk::kFontBase, color_tok};
  tp.fontSpec = &f;
  tp.wrap = !single_line;
  if (single_line) {
    tp.maxLines = 1;
    tp.ellipsis = true;
  }
  el::ui::Text(tp, std::move(mod));
}

// 渲染标题行右侧 32px 高、圆角 12px 操作按钮（outline 导入 / primary+PlusThin 添加）
void renderTabHeaderBtn(const DshPalette& pal,
                        std::wstring_view label,
                        bool primary,
                        bool with_plus_icon,
                        std::function<void()> on_click) {
  const el::Color rest_bg = primary ? pal.btn_primary_fill : el::Color(0u);
  const el::Color hover_bg = primary ? pal.btn_primary_hover : pal.bg_hover;
  const el::Color active_bg = primary ? pal.btn_primary_fill.mix(pal.btn_primary_hover, 0.65f) : pal.bg_active;
  const el::Color border_col = primary ? el::Color(0u) : pal.border_card;
  const float border_w = primary ? 0.f : 0.5f;
  const el::TokenId fg_tok = primary ? el::Tk::kColorBgPage : el::Tk::kColorTextPrimary;

  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod()
          .fixedHeight(32.f)
          .padding(12.f, 0.f)
          .gapSize(5.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center)
          .cursorShape(el::CursorShape::Hand),
      rest_bg, hover_bg, 12.f, border_col, border_w,
      el::ui::makeActivatableHandler(std::move(on_click)),
      [&]() {
        if (with_plus_icon) {
          renderDshIcon(DshIcon::PlusThin, 13.f, primary ? pal.btn_primary_fg : pal.text_primary);
        }
        renderTabText(label, 13.f, 20.f, primary ? 500 : 400, fg_tok, {}, true);
      },
      active_bg, true);
}

// 渲染 28px 高小号按钮（outline sm「安装」/ ghost sm「已安装」「关闭」）
void renderCompactBtn(const DshPalette& pal,
                      std::wstring_view label,
                      bool outline,
                      bool disabled,
                      std::function<void()> on_click) {
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod()
          .fixedHeight(28.f)
          .padding(10.f, 0.f)
          .opacity(disabled ? 0.4f : 1.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center)
          .cursorShape(disabled ? el::CursorShape::NotAllowed : el::CursorShape::Hand),
      el::Color(0u), pal.bg_hover, 8.f,
      outline ? pal.border_card : el::Color(0u), outline ? 0.5f : 0.f,
      disabled ? el::EventFn{} : el::ui::makeActivatableHandler(std::move(on_click)),
      [&]() { renderTabText(label, 12.f, 18.f, 400, el::Tk::kColorTextPrimary, {}, true); },
      pal.bg_active, !disabled, disabled);
}

// 渲染 Outline 胶囊标签（高 19px，0.5px solid border_l4，11px weight 500 text_tertiary）
void renderOutlineStatusTag(std::wstring_view text, const DshPalette& pal) {
  el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
  f.size = 11.f;
  f.lineHeight = 17.f;
  f.weight = 500;
  const std::wstring text_copy(text);

  el::ui::PaintBoxProps pb;
  pb.measure = [text_copy, f](const el::Constraints&) -> el::Size {
    const auto m = el::shaper().measure(text_copy, f, el::kInfinity, false);
    return {std::ceil(m.width) + 16.f, 19.f};
  };
  pb.paint = [text_copy, f, pal](el::Canvas& cv, const el::Rect& r) {
    const float rad = r.h * 0.5f;
    cv.strokeRoundRect(r, rad, pal.border_l4, 0.5f);
    const el::Rect tr{r.x + 8.f, r.y, std::max(0.f, r.w - 16.f), r.h};
    el::paintText(cv, text_copy, f, tr, pal.text_tertiary, el::Align::Center, false, true);
  };
  el::ui::PaintBox(pb);
}

// 渲染「连接器」返回面包屑（旋转 90° ChevronDown + 标签文字）
void renderConnectorsBreadcrumb(std::wstring_view label,
                                const DshPalette& pal,
                                std::function<void()> on_back) {
  el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center), [&]() {
    renderHoverSurface(
        el::LayoutKind::Row,
        el::Mod()
            .padding(6.f, 4.f)
            .gapSize(6.f)
            .alignItems(el::Align::Center)
            .cursorShape(el::CursorShape::Hand),
        el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
        el::ui::makeActivatableHandler(std::move(on_back)),
        [&]() {
          el::ui::Box(
              el::Mod()
                  .fixedWidth(14.f)
                  .fixedHeight(14.f)
                  .alignItems(el::Align::Center)
                  .justifyContent(el::Justify::Center)
                  .rotate(90.f),
              [&]() { renderDshIcon(DshIcon::ChevronDown, 14.f, pal.text_tertiary); });
          renderTabText(label, 12.5f, 18.f, 400, el::Tk::kColorTextPlaceholder, {}, true);
        },
        pal.bg_active, true);
  });
}

// 阻止行尾交互控件的事件冒泡到外层可点行（含禁用态点击防穿透）
bool stopRowActionBubble(el::Event& ev) {
  if ((ev.type == el::EventType::PointerDown || ev.type == el::EventType::PointerUp) && ev.button == 0) {
    ev.stop();
    return true;
  }
  if (ev.type == el::EventType::KeyDown && (ev.vk == el::Key::kEnter || ev.vk == el::Key::kSpace)) {
    ev.stop();
    return true;
  }
  return false;
}

// 渲染带平台支持提示的官方连接器「安装」按钮
void renderOfficialInstallButton(const std::shared_ptr<AppController>& ctrl,
                                 const std::shared_ptr<ConnectorsController>& conn,
                                 const plugin::OfficialConnectorSpec& spec,
                                 bool busy,
                                 const DshPalette& pal) {
  const bool supported = spec.supported_on_current_platform();
  DshRichTooltipOpts tip;
  tip.placement = el::Placement::AboveCenter;
  tip.delay_ms = 250;
  tip.disabled = supported;
  renderDshRichTooltip(
      ctrl->tr(L"此连接器暂不支持当前操作系统", L"This connector is not supported on this platform"),
      tip,
      [&]() {
        renderCompactBtn(
            pal, ctrl->tr(L"安装", L"Install"), true, busy || !supported,
            [conn, cid = spec.id]() {
              if (conn) conn->startOfficialConnectorInstall(cid);
            });
      });
}

}  // namespace

void renderConnectorsTabView(
    const std::shared_ptr<AppController>& ctrl,
    const std::shared_ptr<ConnectorsController>& conn,
    const DshPalette& pal,
    std::function<void(const std::string& id)> on_open_installed_detail,
    std::function<void(const std::string& id)> on_open_preview,
    std::function<void(const std::string& row_id)> on_open_custom_detail,
    std::function<void()> on_open_add_custom,
    std::function<void()> on_open_import) {
  if (!ctrl) return;
  const bool en = ctrl->isEnglish();

  el::ui::Key(fnv1a64("connectors_tab_view"), [&]() {
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
      // 1) 顶部标题行：左「官方连接器」+ 右对齐「导入 MCP 服务器」「添加 MCP 服务器」
      el::ui::Row(
          el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Center),
          [&]() {
            renderTabText(ctrl->tr(L"官方连接器", L"Official connectors"), 14.f, 20.f, 500,
                          el::Tk::kColorTextSecondary, el::Mod().growWeight(1.f), true);

            el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
              renderTabHeaderBtn(pal, ctrl->tr(L"导入 MCP 服务器", L"Import MCP servers"),
                                 false, false, std::move(on_open_import));
              renderTabHeaderBtn(pal, ctrl->tr(L"添加 MCP 服务器", L"Add MCP server"),
                                 true, true, std::move(on_open_add_custom));
            });
          });

      // 开关失败内联提醒
      if (conn && !conn->lastConnectorSwitchFailedId().empty()) {
        const std::string& failed_id = conn->lastConnectorSwitchFailedId();
        std::wstring failed_name = utf::utf8ToWide(failed_id);
        if (const auto* spec = plugin::findOfficialConnectorById(failed_id)) {
          failed_name = utf::utf8ToWide(en ? spec->title_en : spec->title_zh);
        }
        const std::wstring notice_w =
            en ? (L"Couldn’t switch " + failed_name + L" on or off.")
               : (L"无法开启或关闭 " + failed_name);
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
          renderTabText(notice_w, 13.f, 18.f, 400, el::Tk::kColorTextSecondary, el::Mod().growWeight(1.f));
          renderCompactBtn(pal, ctrl->tr(L"关闭", L"Close"), false, false,
                           [conn]() { conn->clearConnectorSwitchFailed(); });
        });
      }

      // 2) 7 行官方连接器（按 officialConnectorsCatalog 固定顺序）
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
        for (const auto& spec : plugin::officialConnectorsCatalog()) {
          const auto info = ctrl->pluginManager().getPluginInfo(spec.id);
          const bool installed = info.has_value() && info->installed;
          const bool enabled = installed && info->enabled_intent;
          const bool busy = conn && conn->isOfficialConnectorBusy(spec.id);
          const std::wstring title_w = utf::utf8ToWide(en ? spec.title_en : spec.title_zh);
          const std::wstring desc_w = utf::utf8ToWide(en ? spec.desc_en : spec.desc_zh);

          el::ui::Key(fnv1a64("official_conn_row:" + spec.id), [&]() {
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod()
                    .fillMaxWidth()
                    .fixedHeight(64.f)
                    .padding(12.f, 0.f)
                    .gapSize(14.f)
                    .alignItems(el::Align::Center)
                    .cursorShape(el::CursorShape::Hand),
                el::Color(0u), pal.bg_hover, 20.f, el::Color(0u), 0.f,
                el::ui::makeActivatableHandler(
                    [installed, cid = spec.id, on_open_installed_detail, on_open_preview]() {
                      if (installed) {
                        if (on_open_installed_detail) on_open_installed_detail(cid);
                      } else {
                        if (on_open_preview) on_open_preview(cid);
                      }
                    }),
                [&]() {
                  renderPluginArtworkTile(spec.id, spec.id, pal, 48.f, 36.f, 16.f);

                  el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                    renderTabText(title_w, 14.f, 20.f, 500, el::Tk::kColorTextPrimary,
                                  el::Mod().fillMaxWidth(), true);
                    renderTabText(desc_w, 12.5f, 18.f, 400, el::Tk::kColorTextSecondary,
                                  el::Mod().fillMaxWidth(), true);
                  });

                  // 行尾操作区独立隔离事件冒泡；已安装开关在连接器 Tab 中绝不触发激活引导弹窗
                  el::ui::Box(
                      el::Mod().alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                      &stopRowActionBubble,
                      [&]() {
                        if (!installed) {
                          el::ui::Key(fnv1a64("conn_inst:" + spec.id), [&]() {
                            renderOfficialInstallButton(ctrl, conn, spec, busy, pal);
                          });
                        } else {
                          el::ui::Key(fnv1a64("conn_sw:" + spec.id), [&]() {
                            renderMonochromeSwitch(
                                pal, enabled, busy,
                                [conn, cid = spec.id](bool next_on) {
                                  if (conn) {
                                    conn->setOfficialConnectorEnabledAsync(
                                        cid, next_on, /*trigger_activation=*/false);
                                  }
                                });
                          });
                        }
                      });
                },
                pal.bg_active, true);
          });
        }
      });

      // 3) 距官方列表 24px 下方（Column gap 12px + 顶内边距 12px）渲染自定义 MCP 服务器列表区块
      el::ui::Box(el::Mod().fillMaxWidth().padding(0.f, 12.f, 0.f, 0.f), [&]() {
        renderCustomMcpServerListSection(ctrl, conn, pal, std::move(on_open_custom_detail));
      });
    });
  });
}

void renderConnectorPreviewPage(
    const std::shared_ptr<AppController>& ctrl,
    const std::shared_ptr<ConnectorsController>& conn,
    const std::string& connector_id,
    const DshPalette& pal,
    std::function<void()> on_back,
    std::function<void(const std::string& id)> on_open_installed_detail) {
  if (!ctrl) return;
  const bool en = ctrl->isEnglish();
  const auto* spec = plugin::findOfficialConnectorById(connector_id);

  el::ui::Key(fnv1a64("conn_preview_page:" + connector_id), [&]() {
    el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
      // 1) 顶部面包屑：旋转 90° ChevronDown + 「连接器 / Connectors」
      renderConnectorsBreadcrumb(ctrl->tr(L"连接器", L"Connectors"), pal, std::move(on_back));

      if (!spec) {
        el::ui::Box(el::Mod().fillMaxWidth().padding(0.f, 24.f, 0.f, 0.f), [&]() {
          renderTabText(ctrl->tr(L"未找到该连接器。", L"Connector not found."), 14.f, 22.f, 400,
                        el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
        });
        return;
      }

      const auto info = ctrl->pluginManager().getPluginInfo(spec->id);
      const bool installed = info.has_value() && info->installed;
      const bool busy = conn && conn->isOfficialConnectorBusy(spec->id);
      const std::wstring title_w = utf::utf8ToWide(en ? spec->title_en : spec->title_zh);
      const std::wstring desc_w = utf::utf8ToWide(en ? spec->desc_en : spec->desc_zh);

      // 2) 头部图标与右侧动作（未安装为 outline sm「安装」，停留期间安装完成后实时切换为 ghost sm「已安装」）
      el::ui::Row(
          el::Mod()
              .fillMaxWidth()
              .padding(0.f, 32.f, 0.f, 0.f)
              .gapSize(12.f)
              .alignItems(el::Align::Center),
          [&]() {
            renderPluginArtworkTile(spec->id, spec->id, pal, 48.f, 36.f, 16.f);
            el::ui::Box(el::Mod().growWeight(1.f));

            if (!installed) {
              renderOfficialInstallButton(ctrl, conn, *spec, busy, pal);
            } else {
              renderCompactBtn(
                  pal, ctrl->tr(L"已安装", L"Installed"), false, false,
                  [cid = spec->id, on_open_installed_detail]() {
                    if (on_open_installed_detail) on_open_installed_detail(cid);
                  });
            }
          });

      // 3) 标题 + 仅未安装时渲染 Outline「未安装」标签 + 简介段
      el::ui::Column(
          el::Mod().fillMaxWidth().padding(0.f, 20.f, 0.f, 0.f).gapSize(8.f),
          [&]() {
            el::ui::Row(
                el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center).wrapItems(true),
                [&]() {
                  renderTabText(title_w, 20.f, 28.f, 500, el::Tk::kColorTextPrimary, {}, true);
                  if (!installed) {
                    renderOutlineStatusTag(ctrl->tr(L"未安装", L"Not installed"), pal);
                  }
                });
            renderTabText(desc_w, 14.f, 22.f, 400, el::Tk::kColorTextSecondary,
                          el::Mod().fillMaxWidth());
          });

      // 4) 2× PNG 功能预览图（min(640px, width)，圆角 12px）
      el::ui::Box(el::Mod().fillMaxWidth().padding(0.f, 32.f, 0.f, 0.f), [&]() {
        renderConnectorPreviewImage(spec->id, en, pal, 640.f);
      });
    });
  });
}

std::vector<PluginWorkspaceEntry> collectConnectorsWorkspaceEntries(
    const std::shared_ptr<AppController>& ctrl,
    const std::shared_ptr<ConnectorsController>& conn) {
  std::vector<PluginWorkspaceEntry> out;
  if (!ctrl) return out;
  const bool en = ctrl->isEnglish();
  auto add_search_title = [](PluginWorkspaceEntry& e, std::string_view title) {
    if (title.empty()) return;
    std::wstring w = utf::utf8ToWide(title);
    if (std::find(e.search_titles.begin(), e.search_titles.end(), w) == e.search_titles.end()) {
      e.search_titles.push_back(std::move(w));
    }
  };

  // 1) 官方连接器目录固定顺序；已安装条目以 pkg: 键复用插件详情，未安装条目以 connector: 键打开预览。
  for (const auto& spec : plugin::officialConnectorsCatalog()) {
    const auto info = ctrl->pluginManager().getPluginInfo(spec.id);
    const bool installed = info.has_value() && info->installed;
    PluginWorkspaceEntry entry;
    entry.kind = PluginWorkspaceEntryKind::OfficialConnector;
    entry.key = installed ? pluginWorkspacePackageSelectionKey(spec.id)
                          : pluginWorkspaceConnectorSelectionKey(spec.id);
    entry.label = utf::utf8ToWide(en ? spec.title_en : spec.title_zh);
    if (entry.label.empty()) entry.label = utf::utf8ToWide(spec.id);
    entry.icon = spec.id;
    entry.enabled = installed && info->enabled_intent;
    add_search_title(entry, spec.title_zh);
    add_search_title(entry, spec.title_en);
    add_search_title(entry, spec.id);
    add_search_title(entry, spec.package_name);
    out.push_back(std::move(entry));
  }

  // 2) 自定义 MCP 行：未识别条目也保留可点击的稳定键；编辑表单跳转按 cordis_row_id 定位。
  if (conn) {
    for (const auto& row : conn->cachedSnapshot().rows) {
      const std::string row_key = !row.cordis_row_id.empty() ? row.cordis_row_id : row.name;
      PluginWorkspaceEntry entry;
      entry.kind = PluginWorkspaceEntryKind::CustomServer;
      entry.key = pluginWorkspaceCustomSelectionKey(row_key);
      entry.label = utf::utf8ToWide(!row.name.empty() ? row.name : row_key);
      entry.icon.clear();
      entry.enabled = !row.disabled;
      add_search_title(entry, row.name);
      add_search_title(entry, row_key);
      out.push_back(std::move(entry));
    }
  }
  return out;
}

}  // namespace dsh::ui
