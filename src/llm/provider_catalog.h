#pragma once

#include "compat/config_store.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::llm {

// 内置 provider 的认证策略。
enum class CatalogAuth : uint8_t {
  ByProtocol,           // 按实际协议选头：anthropic-messages → x-api-key，google-generative-ai → x-goog-api-key，其余 Bearer
  AnthropicTokenAware,  // ANTHROPIC_AUTH_TOKEN（环境层）→ Authorization: Bearer，其余 → x-api-key
  Azure,                // azure-openai-responses → api-key；openai-completions → Bearer
  CloudflareGateway,    // cf-aig-authorization: Bearer <key>，不发送 Authorization / x-api-key
  AwsBedrock,           // AWS_BEARER_TOKEN_BEDROCK 或 AWS_ACCESS_KEY_ID+AWS_SECRET_ACCESS_KEY（SigV4）
  GoogleCloud,          // GOOGLE_CLOUD_API_KEY 作 API key；Vertex 无 API key 时走 ADC/服务账号
  OAuthOnly,            // OAuth 订阅路由；以目录 credential_envs 中的环境访问令牌代替登录流程
};

// 单个模型的能力/协议条目：直接来自锁定的 models JSON 快照。
struct CatalogModelSpec {
  std::string id;
  std::string name;
  std::string protocol;   // DSH-N 协议名；未实现方言保留原名（如 bedrock-converse-stream）
  std::string base_url;   // 模型级 baseUrl（可能含 {CLOUDFLARE_ACCOUNT_ID} 等环境占位符，或对 azure 为空）
  int64_t context_window = 0;
  int max_tokens = 0;
  bool input_text = true;
  bool input_image = false;
  bool reasoning_efforts_specified = false;
  bool has_reasoning_efforts = false;
  std::vector<std::pair<std::string, std::string>> reasoning_efforts;  // level -> wire（off 的空 wire 由协议自行决定）
  std::vector<std::pair<std::string, std::string>> headers;            // 目录模型自带请求头（如 Copilot / NVIDIA）
  std::string thinking_format;
  std::string prompt_cache_key_mode;
  bool requires_non_null_assistant_content = false;
  bool requires_tools_with_tool_history = false;
  std::string thinking_config;       // Google: "level" | "budget"；空表示按模型 ID 回退
  int8_t requires_tool_call_id = -1; // Google: -1 未声明（按模型 ID 回退），0 不发送，1 发送
  // supportsLongCacheRetention（模型 compat 显式值优先，否则按 openai-completions 的主机探测默认）。
  bool supports_long_cache_retention = true;
};

// 单个内置 provider：env/defaultBaseURL/baseURLEnv + 模型清单。
struct CatalogProviderSpec {
  std::string id;
  std::string display_name;
  std::string protocol;         // 路由默认协议（该 provider 模型多数所用方言；逐模型协议以 CatalogModelSpec::protocol 为准）
  std::string default_base_url; // provider-data 的 defaultBaseURL（可为空）
  std::vector<std::string> env;           // provider-data 的 env（原序，含配置类变量）
  std::vector<std::string> base_url_env;  // provider-data 的 baseURLEnv
  CatalogAuth auth = CatalogAuth::ByProtocol;
  std::vector<std::string> credential_envs;  // env 中可直接作为凭据解析的变量（按优先级）
  std::vector<CatalogModelSpec> models;
};

// 内置目录的 44 家 provider。
const std::vector<CatalogProviderSpec>& builtinProviderCatalog();
const CatalogProviderSpec* findBuiltinProviderSpec(std::string_view id);
const CatalogModelSpec* findBuiltinModelSpec(const CatalogProviderSpec& provider, std::string_view model_id);
// 该构建真正实现了线协议的目录模型。
bool isSupportedCatalogProtocol(std::string_view protocol) noexcept;
// modelOverrides 指向目录已删除/不存在的模型 ID 时返回稳定错误文本；有效覆盖返回空。
std::string modelOverrideCatalogError(const CatalogProviderSpec& provider, std::string_view model_id);
// 将目录模型投影为运行时/设置界面使用的 ModelDefinition（能力、上下文、推理档位与显式禁用语义）。
compat::ModelDefinition builtinModelToDefinition(const CatalogModelSpec& model);

}  // namespace dsh::llm
