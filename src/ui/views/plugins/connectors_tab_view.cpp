#include "ui/views/plugins/connectors_tab_view.h"

#include "base/utf.h"
#include "el/widgets/interaction.h"
#include "plugin/builtins/official_connectors_catalog.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/i18n_catalog.h"
#include "ui/views/plugins/connector_preview_image.h"
#include "ui/views/plugins/custom_mcp_views.h"
#include "ui/views/plugins/plugins_views.h"
#include "ui/views/plugins/risk_confirm_modal.h"
#include "ui/widgets/dsh_tooltip.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/localized_text.h"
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
          std::wstring translated = translateUtf8Pair(spec->title_zh, spec->title_en);
          if (!translated.empty()) failed_name = std::move(translated);
        }
        const std::wstring notice_w =
            trFormat(L"无法开启或关闭 {name}", L"Couldn’t switch {name} on or off.", {{L"name", failed_name}});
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
          const std::wstring title_w = translateUtf8Pair(spec.title_zh, spec.title_en);
          const std::wstring desc_w = translateUtf8Pair(spec.desc_zh, spec.desc_en);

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
      const std::wstring title_w = translateUtf8Pair(spec->title_zh, spec->title_en);
      const std::wstring desc_w = translateUtf8Pair(spec->desc_zh, spec->desc_en);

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

void renderConnectorWorkspaceDetail(
    const std::shared_ptr<AppController>& ctrl,
    const std::shared_ptr<ConnectorsController>& conn,
    const std::string& selection_key,
    const DshPalette& pal,
    std::function<void(const std::string& id)> on_open_package_detail,
    std::function<void(const std::string& row_id)> on_open_custom_edit,
    std::function<void()> on_back) {
  auto pending_stdio = el::ui::UseState(std::optional<compat::McpServerConfig>{});
  if (!ctrl) return;
  const bool en = ctrl->isEnglish();

  const bool is_custom = pluginWorkspaceKeyHasPrefix(selection_key, kPluginWorkspaceSelectionCustomPrefix);
  const std::string target_id = is_custom
      ? pluginWorkspaceKeyTarget(selection_key, kPluginWorkspaceSelectionCustomPrefix)
      : pluginWorkspaceKeyTarget(selection_key, kPluginWorkspaceSelectionConnectorPrefix);
  const plugin::OfficialConnectorSpec* spec = is_custom ? nullptr : plugin::findOfficialConnectorById(target_id);

  std::optional<compat::McpServerConfig> custom_row;
  if (is_custom && conn) {
    const auto snap = conn->cachedSnapshot();
    for (const auto& row : snap.rows) {
      const std::string row_key = !row.cordis_row_id.empty() ? row.cordis_row_id : row.name;
      if (row_key == target_id) { custom_row = row; break; }
    }
  }

  el::ui::Key(fnv1a64("conn_ws_detail:" + selection_key), [&]() {
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(22.f), [&]() {
      el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Start), [&]() {
        renderPluginBreadcrumbBar(ctrl->tr(L"连接器", L"Connectors"), pal, on_back);
      });

      if (!spec && !custom_row.has_value()) {
        renderPluginDetailText(ctrl->tr(L"未找到该连接器或服务器。", L"Connector or server not found."), 14.f, 400,
                               el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
        return;
      }

      std::wstring title_w, desc_w;
      std::string art_id, icon_name;
      bool installed = true, enabled = false, busy = false, supported = true, uneditable = false;
      std::wstring custom_transport, custom_endpoint, official_pkg, official_kind;

      if (spec) {
        const auto info = ctrl->pluginManager().getPluginInfo(spec->id);
        installed = info.has_value() && info->installed;
        enabled = installed && info->enabled_intent;
        busy = conn && conn->isOfficialConnectorBusy(spec->id);
        supported = spec->supported_on_current_platform();
        title_w = translateUtf8Pair(spec->title_zh, spec->title_en);
        if (title_w.empty()) title_w = utf::utf8ToWide(spec->id);
        desc_w = translateUtf8Pair(spec->desc_zh, spec->desc_en);
        art_id = spec->id;
        icon_name = spec->id;
        official_pkg = utf::utf8ToWide(spec->package_name);
        official_kind = spec->kind == plugin::OfficialConnectorKind::Cli
            ? std::wstring(ctrl->tr(L"本地 CLI 连接器", L"Local CLI connector"))
            : std::wstring(ctrl->tr(L"远程 MCP（OAuth）", L"Remote MCP (OAuth)"));
      } else {
        const auto& row = *custom_row;
        installed = true;
        enabled = !row.disabled;
        uneditable = row.uneditable;
        busy = conn && conn->isCustomServerBusy(row.cordis_row_id);
        const std::string row_key = !row.cordis_row_id.empty() ? row.cordis_row_id : row.name;
        title_w = utf::utf8ToWide(!row.name.empty() ? row.name : row_key);
        desc_w = uneditable ? std::wstring(ctrl->tr(L"无法识别的自定义条目，请在配置文件中修改。", L"Unrecognized custom entry; edit it in the config file."))
                            : (row.transport == "stdio" ? utf::utf8ToWide(row.command) : utf::utf8ToWide(row.url));
        art_id = "__custom_mcp__";
        custom_transport = utf::utf8ToWide(row.transport);
        custom_endpoint = utf::utf8ToWide(row.transport == "stdio" ? row.command : row.url);
      }

      const ConnectorWorkspaceStatusTone st = resolveConnectorWorkspaceStatus(
          is_custom, installed, enabled, supported, uneditable);
      std::wstring status_text;
      PluginTagTone status_tag_tone = PluginTagTone::Neutral;
      switch (st) {
        case ConnectorWorkspaceStatusTone::NotInstalled:
          status_text = ctrl->tr(L"未安装", L"Not installed"); status_tag_tone = PluginTagTone::Outline; break;
        case ConnectorWorkspaceStatusTone::Enabled:
          status_text = ctrl->tr(L"已启用", L"Enabled"); status_tag_tone = PluginTagTone::Success; break;
        case ConnectorWorkspaceStatusTone::Disabled:
          status_text = ctrl->tr(L"已停用", L"Disabled"); status_tag_tone = PluginTagTone::Neutral; break;
        case ConnectorWorkspaceStatusTone::Unsupported:
          status_text = ctrl->tr(L"当前系统不支持", L"Unsupported on this OS"); status_tag_tone = PluginTagTone::Warning; break;
        case ConnectorWorkspaceStatusTone::Unrecognized:
          status_text = ctrl->tr(L"无法识别", L"Unrecognized"); status_tag_tone = PluginTagTone::Danger; break;
      }

      // 1) 统一 Hero：48px 图标 + 标题 + 状态 badge + 描述（所有连接器类型同一布局）
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(14.f).alignItems(el::Align::Center), [&]() {
        renderPluginArtworkTile(art_id, icon_name, pal, 48.f, 36.f, 16.f);
        el::ui::Row(el::Mod().growWeight(1.f).gapSize(8.f).alignItems(el::Align::Center).wrapItems(true), [&]() {
          renderPluginDetailText(title_w, 20.f, 500, el::Tk::kColorTextPrimary);
          renderPluginStatusTag(status_text, status_tag_tone, pal);
        });
      });
      if (!desc_w.empty()) {
        renderPluginDetailText(desc_w, 14.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
      }

      // 开关失败提示（官方连接器）
      if (spec && conn && !conn->lastConnectorSwitchFailedId().empty() &&
          conn->lastConnectorSwitchFailedId() == spec->id) {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center).wrapItems(true), [&]() {
          renderPluginDetailText(trFormat(L"无法开启或关闭 {name}", L"Couldn’t switch {name} on or off.",
                                           {{L"name", title_w}}),
                                 13.f, 400, el::Tk::kColorDanger, el::Mod().growWeight(1.f));
          emitPluginDetailBtn(ctrl->tr(L"关闭", L"Dismiss"), [conn]() { conn->clearConnectorSwitchFailed(); },
                              el::ui::ButtonType::Default, el::ControlSize::Sm);
        });
      }

      // 2) 统一操作区：独立整行并允许换行，窄右栏下按钮不被截断
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Center).wrapItems(true), [&]() {
        if (spec) {
          if (!installed) {
            emitPluginDetailBtn(ctrl->tr(L"安装", L"Install"),
                                [conn, cid = spec->id]() { if (conn) conn->startOfficialConnectorInstall(cid); },
                                el::ui::ButtonType::Primary, el::ControlSize::Md, busy || !supported);
          } else {
            el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
              renderMonochromeSwitch(pal, enabled, busy, [conn, cid = spec->id](bool next_on) {
                if (conn) conn->setOfficialConnectorEnabledAsync(cid, next_on, /*trigger_activation=*/false);
              });
              renderPluginDetailText(ctrl->tr(L"启用", L"Enabled"), 13.f, 400, el::Tk::kColorTextPrimary);
            });
            emitPluginDetailBtn(ctrl->tr(L"配置与账号", L"Settings & account"),
                                [on_open_package_detail, cid = spec->id]() mutable { if (on_open_package_detail) on_open_package_detail(cid); },
                                el::ui::ButtonType::Default, el::ControlSize::Md);
          }
          if (!supported && !installed) {
            renderPluginDetailText(ctrl->tr(L"此连接器暂不支持当前操作系统", L"This connector is not supported on this platform"),
                                   12.5f, 400, el::Tk::kColorTextPlaceholder);
          }
        } else {
          const auto row = *custom_row;
          const auto snap = conn ? conn->cachedSnapshot() : plugin::ConnectorsSnapshot{};
          el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            renderMonochromeSwitch(pal, !row.disabled, uneditable || busy,
                                   [conn, row, rev = snap.revision, pending_stdio](bool next_on) mutable {
                                     if (!conn) return;
                                     if (next_on && row.transport == "stdio") { pending_stdio.set(row); return; }
                                     conn->setCustomServerEnabledAsync(row.cordis_row_id, next_on, rev);
                                   });
            renderPluginDetailText(ctrl->tr(L"启用", L"Enabled"), 13.f, 400, el::Tk::kColorTextPrimary);
          });
          emitPluginDetailBtn(ctrl->tr(L"编辑配置", L"Edit settings"),
                              [on_open_custom_edit, rid = row.cordis_row_id]() mutable { if (on_open_custom_edit) on_open_custom_edit(rid); },
                              el::ui::ButtonType::Default, el::ControlSize::Md, uneditable);
        }
      });

      // 3) 信息块与功能预览（同一布局骨架）
      el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
        renderPluginDetailSectionTitle(ctrl->tr(L"信息", L"Information"));
        if (spec) {
          renderPluginFactRow(ctrl->tr(L"类型", L"Type"), official_kind, false, pal, true);
          renderPluginFactRow(ctrl->tr(L"包名", L"Package"), official_pkg, true, pal, true);
        } else {
          renderPluginFactRow(ctrl->tr(L"连接方式", L"Transport"), custom_transport, false, pal, true);
          renderPluginFactRow(ctrl->tr(L"命令 / 地址", L"Command / URL"), custom_endpoint, false, pal, false);
        }
      });
      if (spec && hasConnectorPreviewImage(spec->id)) {
        el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
          renderPluginDetailSectionTitle(ctrl->tr(L"功能预览", L"Preview"));
          renderConnectorPreviewImage(spec->id, en, pal, 640.f);
        });
      }
    });
  });

  // 自定义 stdio 开启前风险二次确认
  const auto pending = pending_stdio.get();
  if (is_custom) {
    const std::wstring cmd = pending.has_value() ? utf::utf8ToWide(pending->command) : std::wstring{};
    RiskConfirmModalProps rp;
    rp.open = pending.has_value();
    rp.busy = conn && pending.has_value() && conn->isCustomServerBusy(pending->cordis_row_id);
    rp.title = ctrl->tr(L"运行本地命令？", L"Run a local command?");
    rp.body = trFormat(
        L"启用后，DSH 会以你的用户权限在本机运行“{command}”，不经过沙箱。只启用你信任的命令。",
        L"After you enable it, DSH runs “{command}” on this computer with your user permissions, outside the sandbox. Enable only commands you trust.",
        {{L"command", cmd}});
    rp.acknowledge_label = ctrl->tr(L"我了解这个命令会以我的权限运行", L"I understand this command runs with my permissions");
    rp.cancel_label = ctrl->tr(L"取消", L"Cancel");
    rp.confirm_label = ctrl->tr(L"启用并运行", L"Enable and run");
    rp.on_cancel = [pending_stdio]() mutable { pending_stdio.set(std::nullopt); };
    rp.on_confirm = [conn, pending_stdio, row_id = pending.has_value() ? pending->cordis_row_id : std::string{},
                     rev = conn ? conn->cachedSnapshot().revision : std::string{}]() mutable {
      pending_stdio.set(std::nullopt);
      if (conn && !row_id.empty()) conn->setCustomServerEnabledAsync(row_id, true, rev);
    };
    renderRiskConfirmModal(rp, pal);
  }
}

std::vector<PluginWorkspaceEntry> collectConnectorsWorkspaceEntries(
    const std::shared_ptr<AppController>& ctrl,
    const std::shared_ptr<ConnectorsController>& conn) {
  std::vector<PluginWorkspaceEntry> out;
  if (!ctrl) return out;
  auto add_search_title = [](PluginWorkspaceEntry& e, std::string_view title) {
    if (title.empty()) return;
    std::wstring w = utf::utf8ToWide(title);
    if (std::find(e.search_titles.begin(), e.search_titles.end(), w) == e.search_titles.end()) {
      e.search_titles.push_back(std::move(w));
    }
  };

  // 1) 官方连接器目录固定顺序：安装与否统一用 connector: 键进入逐条统一 section 详情，安装状态翻转时选择键不变。
  for (const auto& spec : plugin::officialConnectorsCatalog()) {
    const auto info = ctrl->pluginManager().getPluginInfo(spec.id);
    const bool installed = info.has_value() && info->installed;
    PluginWorkspaceEntry entry;
    entry.kind = PluginWorkspaceEntryKind::OfficialConnector;
    entry.key = pluginWorkspaceConnectorSelectionKey(spec.id);
    entry.label = translateUtf8Pair(spec.title_zh, spec.title_en);
    if (entry.label.empty()) entry.label = utf::utf8ToWide(spec.id);
    entry.icon = spec.id;
    entry.enabled = installed && info->enabled_intent;
    add_search_title(entry, spec.title_zh);
    add_search_title(entry, spec.title_en);
    add_search_title(entry, spec.id);
    add_search_title(entry, spec.package_name);
    add_search_title(entry, spec.desc_zh);
    add_search_title(entry, spec.desc_en);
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
