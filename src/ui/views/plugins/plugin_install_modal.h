#pragma once

#include "el/ui.h"
#include "ui/state/app_controller.h"
#include "ui/state/connectors_controller.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>
#include <string>

namespace dsh::ui {

// 官方连接器四阶段即时安装向导弹窗（Starting/Running/Applying/Cancelling -> Done / Failed / Confirmed）
void renderOfficialConnectorInstallModal(const std::shared_ptr<AppController>& ctrl,
                                         const std::shared_ptr<ConnectorsController>& conn,
                                         const DshPalette& pal);

// 官方连接器专用卸载确认弹窗（不含“同时删除本地数据”复选框，保留厂商 CLI 登录态与第三方 OAuth 授权）
void renderOfficialConnectorUninstallModal(
    const std::shared_ptr<AppController>& ctrl,
    const std::shared_ptr<ConnectorsController>& conn,
    const DshPalette& pal,
    el::State<std::string> confirm_uninstall_id,
    std::function<void(const std::string&)> on_uninstalled);

}  // namespace dsh::ui
