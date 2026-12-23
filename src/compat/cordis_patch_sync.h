#pragma once

#include "base/result.h"
#include "compat/config_store.h"

#include <cstdint>
#include <filesystem>
#include <string_view>

namespace dsh::compat {

// 读取文件修改时间（毫秒时间戳；文件不存在或出错返回 0）
int64_t readFileMtimeMs(const std::filesystem::path& path);

// 判断插件是否属于常驻基础共享插件（subagent / web-search：开关与配置均唯一由 cordis.patch.yml 管理）
bool isSharedCordisBasePluginId(std::string_view plugin_id) noexcept;

// 判断插件是否属于实验性共享配置插件（cot-translation / plugin-market：启停开关归 dsh-native/config.json，配置项唯一归 cordis.patch.yml）
bool isSharedCordisConfigPluginId(std::string_view plugin_id) noexcept;

// 将 DSH-N 中相对于 baseline 发生变化的非 MCP 共享配置按段原位回写至 $DSH_HOME/profiles/desktop/cordis.patch.yml：
// - 涵盖 10 项共享设置、llm-deepseek、llm-pi-ai 及共享插件配置（MCP 统一经 ConfigStore::mutateMcpPatch 独占写入）；
// - 若共享段均未变化则零磁盘写入并返回 false；实际改写文件后返回 true；
// - 严格保留原文件中所有未知插件段落、注释、- insert: 条目与 !!js 表达式。
Result<bool> syncSharedSettingsToCordisPatch(const std::filesystem::path& desktop_patch_path,
                                             const NativeUiConfig& cfg,
                                             const NativeUiConfig& baseline,
                                             bool patch_lock_held = false);

}  // namespace dsh::compat
