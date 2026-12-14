#pragma once

#include "plugin/services/action_cards_service.h"
#include "ui/model/view_types.h"
#include "ui/state/app_controller.h"
#include "ui/state/connectors_controller.h"
#include "ui/theme/dsh_theme.h"

#include <memory>
#include <optional>

namespace dsh::ui {

// 渲染对话内官方插件 / 官方应用连接器推荐卡片（对齐原版 ui-plugin-recommendations 5 状态矩阵）：
// - installable（未安装官方连接器，纯文本标题 + 安装并启用）
// - installing（纯内存 in_flight_ 命中，全禁用 + 正在安装… / 正在处理…）
// - offered（已安装未启用，可点整块跳详情 + 启用 / 重试启用 + 本地化失败提示）
// - enabled_connector（已启用且非 dismissed/failed，底栏左状态 + 右「连接账号」跳详情）
// - dismissed / failed 守卫（永不展示「连接账号」）
void renderOfficialPluginRecommendationCard(
    const std::shared_ptr<AppController>& ctrl,
    const std::shared_ptr<ConnectorsController>& conn,
    const ChatDisplayItem& item,
    const plugin::ActionCardProposal& prop,
    const std::optional<plugin::ActionCardDecision>& decision,
    const DshPalette& pal);

}  // namespace dsh::ui
