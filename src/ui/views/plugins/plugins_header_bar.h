#pragma once

#include "el/ui.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace dsh::ui {

// 插件页固定 52px 单行顶栏渲染参数（1 个标签时显示页面标题，2+ 标签时显示标签列表）
struct PluginsHeaderBarProps {
  std::wstring_view title;
  std::wstring_view intro;
  std::wstring_view intro_tooltip;
  float scroll_y = 0.f;  // 内容滚动偏移，仅用于决定底部分隔线是否显示
  bool show_connectors_tab = false;
  bool show_market_tab = false;
  std::string_view active_tab = "installed";  // "installed" | "discover"
  bool refreshing = false;
  bool has_active_install_task = false;
  bool creator_available = true;
  std::function<void(const std::string&)> on_tab_change;
  std::function<void()> on_refresh;
  std::function<void()> on_open_add_modal;
  std::function<void()> on_create_plugin;
  std::function<void()> on_open_surface;
};

// 渲染插件管理页固定 52px 单行顶栏；工具栏仅已安装标签显示，滚动后底缘显示 0.5px 分隔线
void renderPluginsHeaderBar(const std::shared_ptr<AppController>& ctrl,
                            const PluginsHeaderBarProps& props,
                            const DshPalette& pal);

}  // namespace dsh::ui
