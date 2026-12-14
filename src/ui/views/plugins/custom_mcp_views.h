#pragma once

#include "ui/state/app_controller.h"
#include "ui/state/connectors_controller.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>
#include <string>

namespace dsh::ui {

// 渲染自定义 MCP 服务器列表区块（非整行可点、失败态保持开关 ON、stdio 开启前弹风险二次确认）
void renderCustomMcpServerListSection(
    const std::shared_ptr<AppController>& ctrl,
    const std::shared_ptr<ConnectorsController>& conn,
    const DshPalette& pal,
    std::function<void(const std::string& row_id)> on_open_detail);

// 渲染自定义 MCP 服务器新建/编辑详情表单页（最大宽 640px，支持外部变更心跳感知、11 项校验与 stdio 风险确认）
void renderCustomMcpServerDetailPage(
    const std::shared_ptr<AppController>& ctrl,
    const std::shared_ptr<ConnectorsController>& conn,
    const std::string& row_id_or_empty,
    const DshPalette& pal,
    std::function<void()> on_back);

}  // namespace dsh::ui
