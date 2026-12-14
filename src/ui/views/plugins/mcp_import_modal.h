#pragma once

#include "ui/state/app_controller.h"
#include "ui/state/connectors_controller.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>

namespace dsh::ui {

// 从 Codex / Claude Code 导入外部 MCP 服务器零跳动模态框
void renderMcpImportModal(const std::shared_ptr<AppController>& ctrl,
                          const std::shared_ptr<ConnectorsController>& conn,
                          const DshPalette& pal,
                          bool open,
                          std::function<void()> on_close,
                          std::function<void(bool)> on_importing_changed = {});

}  // namespace dsh::ui
