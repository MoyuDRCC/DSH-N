#pragma once

#include "compat/config_store.h"
#include "el/ui.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::ui {

// 视图层注入的双语源文翻译能力：zh/en 源文交由当前语言目录解析，六语种不再回退英文。
using ModelTranslationFn = std::function<std::wstring(const wchar_t*, const wchar_t*)>;

// 内置第三方提供商目录条目
struct CatalogProviderSpec {
  compat::ModelRouteProfile profile;
  std::vector<std::string> env_fallbacks;  // 可直接作为凭据的 env 候选（目录 credential_envs；运行期按此顺序回退，界面用于 ? 提示与密钥探测）
  std::vector<std::string> base_url_env;   // 端点环境变量名（如 AZURE_OPENAI_BASE_URL）
};

struct ProtocolReasoningRule {
  std::vector<std::string> levels;  // 允许声明的档位（按升级顺序）
  bool levels_only = false;         // 为真时禁止 off 与自定义 API 参数值（Gemini 协议规则）
};

struct RetryPolicyDraftValidation {
  bool ok = true;
  std::wstring message;
  std::string field;  // "maxRetries" | "retryableCodes" | "initialDelayMs" | "maxDelayMs" | "jitterRatio"
};

struct ModelsListValidation {
  bool ok = true;
  size_t index = 0;
  std::wstring message;
};

// 内置目录与默认模型
const std::vector<CatalogProviderSpec>& builtinThirdPartyCatalogSpecs();
const CatalogProviderSpec* findCatalogProviderSpec(std::string_view provider_id);
// 目录提供商在设置页展示/托管密钥时首选的环境引用名：优先 *_API_KEY，其次 credential_envs 首项，最后按路由派生。
std::string catalogApiKeyEnvRef(std::string_view provider_id);
std::vector<compat::ModelDefinition> defaultDeepSeekCatalog();

// 4 种 API 协议选项与约束规则
const std::vector<el::ui::SelectOption>& supportedModelProtocolOptions();
std::wstring protocolDisplayLabel(std::string_view protocol);
bool protocolNeedsKey(std::string_view protocol) noexcept;
std::wstring protocolBaseUrlPlaceholder(std::string_view protocol);
ProtocolReasoningRule protocolReasoningRule(std::string_view protocol);

// 路由标识、URL、密钥与容量校验
std::string deriveKeyRefFromRoute(std::string_view route);
bool isValidRouteId(std::string_view route) noexcept;
bool isValidHttpUrl(std::string_view url) noexcept;
std::wstring validateApiKeyDraft(std::wstring_view raw, bool is_new, const ModelTranslationFn& tr);
std::wstring validateApiKeyDraft(std::wstring_view raw, bool is_new, bool is_english);

// 容量简写格式化与严格解析（空串返回 nullopt 表示继承，非法文本返回 -1）
std::wstring formatCapacityShort(int64_t val);
std::optional<int64_t> parseCapacityStrict(std::wstring_view text, bool& out_invalid);

// 模型列表与推理等级校验
ModelsListValidation validateModelsList(const std::vector<compat::ModelDefinition>& models,
                                        const std::vector<std::pair<std::wstring, std::wstring>>& raw_capacities,
                                        bool check_reasoning,
                                        const ProtocolReasoningRule& rule,
                                        const ModelTranslationFn& tr);
ModelsListValidation validateModelsList(const std::vector<compat::ModelDefinition>& models,
                                        const std::vector<std::pair<std::wstring, std::wstring>>& raw_capacities,
                                        bool check_reasoning,
                                        const ProtocolReasoningRule& rule,
                                        bool is_english);

// 内置重试错误码与重试策略校验
struct RetryCodeDescriptor {
  const char* code;
  const wchar_t* zh;
  const wchar_t* en;
};
const std::vector<RetryCodeDescriptor>& builtinRetryCodeDescriptors();
const std::vector<std::string>& defaultRetryableCodes();
std::wstring retryCodeDisplayLabel(std::string_view code, const ModelTranslationFn& tr);
std::wstring retryCodeDisplayLabel(std::string_view code, bool is_english);

}  // namespace dsh::ui
