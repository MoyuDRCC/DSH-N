#pragma once

#include "plugin/services/session_ext_services.h"
#include "plugin/plugin_types.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/dsh_theme.h"
#include "ui/widgets/view_common.h"

#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace dsh::ui {

// 插件管理中心多级页面路由（支持列表 / 实验性更多 / 插件详情 / 市场详情 / 官方连接器预览 / 自定义 MCP 表单）
struct PluginViewRoute {
  enum class Kind : uint8_t {
    List = 0,               // 主列表页（内置插件配置 / 实验性插件 / 已安装插件）
    More = 1,               // 二级「实验性插件」完整列表页
    PackageDetail = 2,      // 单个插件详情与配置页
    MarketDetail = 3,       // 发现市场条目详情页
    ConnectorPreview = 4,   // 未安装官方连接器预览页
    CustomServerDetail = 5, // 自定义 MCP 新建/编辑表单页（target_id 为 cordis_row_id 或空串）
  };

  Kind kind = Kind::List;
  std::string target_id;    // 插件 ID、市场条目 ID 或自定义 MCP 行 ID
  bool from_more = false;   // 是否从「更多」二级页进入详情页
  std::string return_tab;   // 非空时表示返回目标标签页（如 "connectors" / "discover"）
};

enum class PluginTagTone : uint8_t {
  Neutral,
  Info,
  Danger,
  Success,
  Warning,
  Outline,
};

// 渲染原版 36x36 彩色插件矢量插画（实现于 plugins_artwork.cpp）
void renderPluginArtworkGlyph(std::string_view plugin_id, float size = 36.f);

// 渲染自定义内联 SVG 或 SVG Data URI（返回 false 表示非合法 SVG，可回退到内置图标）
bool renderCustomSvgIcon(std::string_view svg_or_data_uri,
                         float size,
                         el::Color tint = el::Color(0xFF658EFFu));

// 原版 48×48（列表卡/详情页头，36px 彩色插画）或 40×40（组件行，30px 彩色插画）极细描边图标框
void renderPluginArtworkTile(std::string_view plugin_id,
                             std::string_view icon_name,
                             const DshPalette& pal,
                             float box_size = 48.f,
                             float icon_size = 36.f,
                             float radius = 10.f);

// 紧凑状态胶囊标签（对齐原版 .statusTag：高 18px，支持语义底色与透明描边变体）
inline void renderPluginStatusTag(std::wstring_view text, PluginTagTone tone, const DshPalette& pal) {
  el::Color bg = pal.bg_hover;
  el::Color border_col(0u);
  float border_w = 0.f;
  el::TokenId fg = el::Tk::kColorTextSecondary;
  switch (tone) {
    case PluginTagTone::Info:
      bg = pal.bg_preview_badge;
      fg = el::Tk::kColorPrimary;
      break;
    case PluginTagTone::Danger:
      bg = pal.hover_danger;
      fg = el::Tk::kColorDanger;
      break;
    case PluginTagTone::Success:
      bg = pal.diff_add_bg;
      fg = el::Tk::kColorSuccess;
      break;
    case PluginTagTone::Warning:
      bg = pal.warning.withAlpha(0.12f);
      fg = warnLabelToken();
      break;
    case PluginTagTone::Outline:
      bg = el::Color(0u);
      border_col = pal.border_l4;
      border_w = 0.5f;
      fg = el::Tk::kColorTextSecondary;
      break;
    case PluginTagTone::Neutral:
      break;
  }
  el::Modifier mod = el::Mod()
                         .fixedHeight(18.f)
                         .background(bg)
                         .radius(999.f)
                         .padding(7.f, 0.f)
                         .alignItems(el::Align::Center)
                         .justifyContent(el::Justify::Center);
  if (border_w > 0.f) mod.border(border_col, border_w);
  el::ui::Box(
      std::move(mod),
      [&]() {
        el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
        f.size = 10.5f;
        f.weight = 500;
        f.lineHeight = 0.f;
        el::ui::TextProps tp{text, el::Tk::kFontBase, fg};
        tp.fontSpec = &f;
        tp.wrap = false;
        tp.maxLines = 1;
        el::ui::Text(tp);
      });
}

// 状态圆点（运行中绿 / 停用灰 / 异常红 / 加载蓝）
inline void renderPluginStateDot(el::Color col, float sz = 7.f) {
  el::ui::Box(el::Mod().fixedWidth(sz).fixedHeight(sz).background(col).radius(999.f));
}

// 原版专属配置卡片、CUA 权限面板与多源索引管理弹窗（实现于 plugins_config_cards.cpp / plugins_schema_form.cpp）
bool renderBuiltinPluginCustomConfigCard(const std::shared_ptr<AppController>& ctrl,
                                         const plugin::PluginRuntimeInfo& p,
                                         const DshPalette& pal);

void renderCuaPermissionConfigCard(const std::shared_ptr<AppController>& ctrl,
                                   const plugin::PluginRuntimeInfo& p,
                                   const DshPalette& pal);

void renderTimelineConfigCard(const std::shared_ptr<AppController>& ctrl,
                              const plugin::PluginRuntimeInfo& p,
                              const DshPalette& pal);

void renderStagedPluginSchemaForm(const std::shared_ptr<AppController>& ctrl,
                                  const plugin::PluginRuntimeInfo& p,
                                  const DshPalette& pal);

void renderMarketSourcesModal(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              el::State<bool> open);

// 详情页、市场详情页与安装/卸载弹窗（实现于 plugins_detail_view.cpp）
void renderPluginDetailPage(const std::shared_ptr<AppController>& ctrl,
                            const plugin::PluginRuntimeInfo& p,
                            const DshPalette& pal,
                            el::State<PluginViewRoute> route,
                            el::State<std::string> active_tab,
                            el::State<std::string> confirm_uninstall_id);

void renderMarketEntryDetailPage(const std::shared_ptr<AppController>& ctrl,
                                 const plugin::MarketCatalogEntry& entry,
                                 const DshPalette& pal,
                                 el::State<PluginViewRoute> route,
                                 el::State<std::string> active_tab,
                                 el::State<std::optional<plugin::MarketCatalogEntry>> confirm_install_entry);

void renderPluginInstallModal(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              el::State<bool> open,
                              el::State<PluginViewRoute> route,
                              el::State<std::string> active_tab);

void renderPluginUninstallModal(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal,
                                el::State<std::string> confirm_uninstall_id,
                                el::State<PluginViewRoute> route);

}  // namespace dsh::ui
