#pragma once

#include "ui/state/app_controller.h"
#include "ui/state/connectors_controller.h"
#include "ui/theme/dsh_theme.h"
#include "ui/views/plugins/plugins_workspace_model.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace dsh::ui {

// 汇总官方连接器与自定义 MCP 条目，供已安装工作区左侧 Connectors 区块使用（官方连接器统一用 connector: 键）。
std::vector<PluginWorkspaceEntry> collectConnectorsWorkspaceEntries(
    const std::shared_ptr<AppController>& ctrl,
    const std::shared_ptr<ConnectorsController>& conn);

// Connectors 分区逐条统一详情：官方连接器与自定义 MCP 共用标题、状态 badge、描述、操作区与信息块布局。
void renderConnectorWorkspaceDetail(
    const std::shared_ptr<AppController>& ctrl,
    const std::shared_ptr<ConnectorsController>& conn,
    const std::string& selection_key,
    const DshPalette& pal,
    std::function<void(const std::string& id)> on_open_package_detail,
    std::function<void(const std::string& row_id)> on_open_custom_edit,
    std::function<void()> on_back);

// 渲染「插件 -> 连接器」标签页主体：官方连接器列表、导入/添加按钮及下方自定义 MCP 列表区块
void renderConnectorsTabView(
    const std::shared_ptr<AppController>& ctrl,
    const std::shared_ptr<ConnectorsController>& conn,
    const DshPalette& pal,
    std::function<void(const std::string& id)> on_open_installed_detail,
    std::function<void(const std::string& id)> on_open_preview,
    std::function<void(const std::string& row_id)> on_open_custom_detail,
    std::function<void()> on_open_add_custom,
    std::function<void()> on_open_import);

// 渲染未安装官方连接器预览页（含顶部返回面包屑、实时安装态过渡按钮、Outline 未安装标签与 2× PNG 预览图）
void renderConnectorPreviewPage(
    const std::shared_ptr<AppController>& ctrl,
    const std::shared_ptr<ConnectorsController>& conn,
    const std::string& connector_id,
    const DshPalette& pal,
    std::function<void()> on_back,
    std::function<void(const std::string& id)> on_open_installed_detail);

}  // namespace dsh::ui
