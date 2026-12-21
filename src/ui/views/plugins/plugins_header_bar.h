#pragma once

#include "el/ui.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace dsh::ui {

// 插件页吸顶折叠顶栏渲染参数（对齐原版 PluginManagerPage pageBar 与 header-scroll.ts）
struct PluginsHeaderBarProps {
  std::wstring_view title;
  std::wstring_view intro;
  std::wstring_view intro_tooltip;
  float scroll_y = 0.f;  // 经 clampPluginHeaderScroll 钳制后的滚动偏移
  bool show_connectors_tab = false;
  bool show_market_tab = false;
  std::string_view active_tab = "installed";  // "installed" | "connectors" | "discover"
  bool refreshing = false;
  bool has_active_install_task = false;
  bool creator_available = true;
  std::function<void(const std::string&)> on_tab_change;
  std::function<void()> on_refresh;
  std::function<void()> on_open_add_modal;
  std::function<void()> on_create_plugin;
  std::function<void()> on_open_surface;
};

// 按是否存在标签页返回吸顶顶栏的完整折叠滚动距离（像素）
float pluginHeaderCollapseDistance(bool has_tabs) noexcept;

// 将 ScrollProps::onOffsetObserved 原始滚动偏移钳制到 [0, collapse_dist]：
// 仅当变化超过 0.5px 或触达 0 / collapse_dist 端点时更新，越过折叠距离后零重组
float clampPluginHeaderScroll(float raw_offset,
                              float prev_clamped,
                              float collapse_dist) noexcept;

// 渲染插件管理页吸顶折叠顶栏（无 Tab 裁切 intro 留 title；有 Tab 将 title+intro 上移裁出并停靠 TabsSm）
void renderPluginsHeaderBar(const std::shared_ptr<AppController>& ctrl,
                            const PluginsHeaderBarProps& props,
                            const DshPalette& pal);

}  // namespace dsh::ui
