#pragma once

#include "plugin/services/connector_account_service.h"
#include "ui/state/app_controller.h"
#include "ui/state/connectors_controller.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>
#include <string>

namespace dsh::ui {

// 1) 详情页标题行末尾胶囊状态徽章（Checking 无 Tag；Connecting 蓝 / Connected 绿 / Disconnected 描边 / Unavailable 琥珀）
void renderConnectorAccountBadge(const plugin::ConnectorAccountEntry& entry,
                                 bool en,
                                 const DshPalette& pal);

// 2) 自定义 OAuth MCP 列表行右侧紧凑状态（仅渲染 5 阶段 StateDot + 状态文字，不渲染操作按钮）
void renderConnectorAccountCompactStatus(const plugin::ConnectorAccountEntry& entry,
                                         bool en,
                                         const DshPalette& pal);

// 3) 插件详情页账号管理区块（位于 Markdown 详情之后、组件列表之前）
void renderConnectorAccountSection(const std::shared_ptr<AppController>& ctrl,
                                   const std::shared_ptr<ConnectorsController>& conn,
                                   const plugin::ConnectorAccountEntry& entry,
                                   const DshPalette& pal);

// 4) 激活引导弹窗（ConnectorActivationModal）与账号危险操作二次确认弹窗
void renderConnectorActivationAndConfirmModals(
    const std::shared_ptr<AppController>& ctrl,
    const std::shared_ptr<ConnectorsController>& conn,
    const DshPalette& pal,
    std::function<void(const std::string& plugin_id)> on_open_detail);

}  // namespace dsh::ui
