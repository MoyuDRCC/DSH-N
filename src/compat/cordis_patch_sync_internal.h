#pragma once

#include "compat/config_store.h"

#include <nlohmann/json.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace dsh::compat::cordis_patch_detail {

// 共享配置差异判定：逐字段结构化比较，供脏段检测与渲染复用
bool sameRetryPolicy(const RetryPolicyConfig& a, const RetryPolicyConfig& b);
bool sameModelDef(const ModelDefinition& a, const ModelDefinition& b);
bool sameProviderList(const std::vector<ModelRouteProfile>& a, const std::vector<ModelRouteProfile>& b);
const PluginSavedState* findPluginState(const NativeUiConfig& cfg, std::string_view pid);
bool sameBasePluginSavedState(const NativeUiConfig& a, const NativeUiConfig& b, std::string_view pid);
bool samePluginConfigOnly(const NativeUiConfig& a, const NativeUiConfig& b, std::string_view pid);
std::string jsonStrOr(const nlohmann::json& obj, const char* key);

// YAML 片段渲染（供 llm-deepseek / llm-pi-ai / cua-windows 共享配置写回）
void appendJsonYamlBlock(std::string_view key, const nlohmann::json& value, std::vector<std::string>& out);
void appendRetryPolicyYaml(std::vector<std::string>& out, int base_indent, const RetryPolicyConfig& rp);
void appendModelsYaml(std::vector<std::string>& out, int base_indent,
                      const std::vector<ModelDefinition>& models, bool is_deepseek);
std::vector<std::string> renderProvidersSubBlockIncremental(
    const std::vector<std::string>& existing_lines,
    const std::vector<ModelRouteProfile>& providers,
    const std::vector<ModelRouteProfile>& baseline_providers);

}  // namespace dsh::compat::cordis_patch_detail
