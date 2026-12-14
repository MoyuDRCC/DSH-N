#pragma once

#include "compat/config_store.h"

#include <filesystem>
#include <vector>

namespace dsh::compat {

// 按 provider_id 更新或追加提供商路由配置
void upsertProviderProfile(std::vector<ModelRouteProfile>& list, ModelRouteProfile profile);

// 解析原版 $DSH_HOME/profiles/desktop/cordis.patch.yml 中的非 MCP 共享配置：
// 严格按白名单读取 DSH 与 DSH-N 双方支持的公共功能，自动屏蔽未知插件、不支持嵌套块与 !!js 表达式
void mergeCordisProfileFiles(const std::filesystem::path& desktop_patch_path,
                             NativeUiConfig& cfg);

}  // namespace dsh::compat
