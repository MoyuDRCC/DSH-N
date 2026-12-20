#pragma once

#include "base/result.h"
#include "plugin/plugin_types.h"

#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin {

// 当前宿主版本（DSH_APP_VERSION）：兼容 preflight 与精确版本豁免共用同一来源
std::string_view hostRuntimeVersion();

// 从原始 plugin.json 读取宿主版本要求：engines.dsh 优先；否则收集 @deepseek-ai/dsh 与 @deepseek-ai/dsh-* peerDependencies
PluginHostRequirement parsePluginHostRequirement(const nlohmann::json& manifest_json);
PluginHostRequirement readPluginHostRequirementFromDir(const std::filesystem::path& bundle_dir);
PluginHostRequirement readPluginHostRequirementFromPackage(const std::filesystem::path& pkg_path);

// 与 rc.4 evaluatePluginCompatibility 对齐：engines.dsh 单独决定；否则逐个校验 dsh peer；
// workspace:^ / workspace:~ / workspace:* 视为当前宿主版本；预发布版本参与全部区间比较；空区间与非法区间均不满足
PluginHostCompatibility evaluatePluginHostCompatibility(
    const std::string& id, const std::string& version, const PluginHostRequirement& requirement,
    const std::map<std::string, std::vector<std::string>>& exemptions);

// 严格 SemVer：精确版本（不含范围、v 前缀、空白、通配）与比较（忽略 build 元数据）
bool isExactPluginVersion(std::string_view value);
int compareExactPluginVersion(std::string_view a, std::string_view b);

// runtime.type == "command" 只是 MCP server 声明，不是等价插件运行时（无 host API / UI 槽位 / hooks）
std::string unsupportedRuntimeDiagnostic(std::string_view runtime_type);

// ---- rc.4 profiles/desktop/compatibility.json 精确版本豁免 ----
// 文件是插件独立元数据：{"owner@exact-version": ["<exact-dsh-version>", ...]}；损坏文件不授权任何插件但可读。
// owner 同时接受 DSH-N 插件 id（如 my-plugin）与 rc.4 风格 npm 包名（如 pkg、@scope/pkg），两套键共存于同一文件。
// 评估按调用方给出的插件身份（DSH-N 为 manifest id）做精确 owner@version 匹配；键与对应 runtime 都必须是精确 SemVer。
struct VersionExemptionFile {
  std::map<std::string, std::vector<std::string>> exemptions;
  std::vector<std::string> warnings;
  bool rewritable = true;
};

std::filesystem::path compatibilityFilePath(const std::filesystem::path& dsh_home);
VersionExemptionFile readVersionExemptions(const std::filesystem::path& dsh_home);
// 校验并原子写入一条授予/撤销（授予需 accept_risk 且只能针对当前宿主精确版本；撤销可按历史 runtime）；不重载已运行插件
// package_version 接受 DSH-N 插件 id@version 或 rc.4 npm package-name@version（含 @scope/name）
Result<void> writeVersionExemption(const std::filesystem::path& dsh_home, std::string_view package_version,
                                   std::string_view runtime_version, bool enabled, bool accept_risk);

}  // namespace dsh::plugin
