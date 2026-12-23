#pragma once

#include "account/deepseek_account.h"
#include "base/result.h"
#include "compat/attachments.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "llm/deepseek/ds_files_service.h"
#include "llm/deepseek/ds_models_catalog.h"
#include "llm/types.h"
#include "net/http_transport.h"
#include "net/sse_parser.h"

#include <functional>
#include <memory>
#include <shared_mutex>
#include <stop_token>
#include <string>
#include <unordered_map>
#include <vector>

namespace dsh::llm {

using ChunkCallback = std::function<void(const StreamChunk&)>;

struct RetryPolicy {
  std::string mode = "normal";  // "normal" | "always" | "off"
  int max_retries = 5;
  std::vector<std::string> retryable_codes = {
      "EMPTY_RESPONSE", "INVALID_TOOL_ARGUMENTS", "RATE_LIMIT", "SERVER", "TIMEOUT", "TRANSPORT",
  };
  int64_t base_delay_ms = 500;
  int64_t max_delay_ms = 10'000;
  double jitter_ratio = 0.1;

  static RetryPolicy fromConfig(const compat::RetryPolicyConfig& cfg);

  bool shouldRetry(const Error& err) const noexcept;

  int64_t computeDelayMs(int attempt) const noexcept {
    int64_t d = std::max<int64_t>(50, base_delay_ms);
    for (int i = 0; i < std::min(attempt, 10); ++i) {
      d = std::min(max_delay_ms, d * 2);
    }
    return std::min(d, max_delay_ms);
  }
};

struct ProviderInfo {
  std::string id;
  std::string display_name;
  std::string protocol;
  std::vector<compat::ModelDefinition> models;
  int64_t default_context_window = 1'000'000;
  // 目录/配置诊断（如已保存的 modelOverrides 指向目录中已删除的模型 ID）。
  std::vector<std::string> diagnostics;
};

struct OpenAiResponsesSseState {
  int text_block_idx = -1;
  int reasoning_block_idx = -1;
  int next_block_idx = 0;
  bool saw_tool_call = false;
  std::optional<Error> stream_error;
  std::unordered_map<int, int> output_idx_to_block;
  std::unordered_map<std::string, int> item_id_to_block;
};

struct GeminiSseState {
  int text_block_idx = -1;
  int reasoning_block_idx = -1;
  int next_block_idx = 0;
  int tool_call_seq = 0;
  bool saw_tool_call = false;
  std::optional<Error> stream_error;
};

class ILlmProvider {
public:
  virtual ~ILlmProvider() = default;
  virtual ProviderInfo info() const = 0;
  virtual RetryPolicy retryPolicy() const { return {}; }
  // 仅 DeepSeek 官方推理端点支持附带 sessionLogSlice 增量上传（按域名门控）
  virtual bool supportsDeepSeekSessionLogUpload() const noexcept { return false; }

  // 执行流式生成调用：每产生一个增量块即时回调 on_chunk；支持 std::stop_token 与重试
  virtual Result<void> generateStream(
      const GenerateRequest& req,
      const ChunkCallback& on_chunk,
      std::stop_token stop) = 0;
};

// 统一 Provider 路由表（内置 DeepSeek Messages、Anthropic Messages、OpenAI Completions / Responses + 自定义中转）
// OpenAI 协议请求体序列化选项（置于命名空间作用域以满足 Clang C++20 类内默认实参约束）
struct OpenAiWireOptions {
  std::string thinking_format;             // "deepseek" | "qwen" | "zai" | "openrouter" | "openai" | ""
  bool use_max_completion_tokens = false;  // OpenAI 官方端点使用 max_completion_tokens
  bool supports_reasoning_content = true;  // 是否允许在 assistant 消息中回放 reasoning_content
  // OpenAI compat 字段
  std::string prompt_cache_key_mode;                // "" / "auto" | "enabled" | "disabled"
  bool requires_non_null_assistant_content = false; // 纯 tool_calls assistant 消息发 "" 而非 null
  bool requires_tools_with_tool_history = false;    // 历史含工具调用且当前无 tools 时发 "tools": []
  bool can_disable_reasoning = true;                // 模型是否允许显式关闭思考（无 off 档位的常驻推理模型不发 disabled）
};

class ProviderRegistry {
public:
  ProviderRegistry(std::shared_ptr<net::IHttpTransport> transport,
                   std::shared_ptr<compat::CredentialStore> credentials,
                   std::shared_ptr<account::DeepSeekAccountService> account = nullptr,
                   std::shared_ptr<compat::AttachmentStore> attachments = nullptr,
                   std::filesystem::path dsh_home = {});
  ~ProviderRegistry();

  // 注入附件存储与 DSH_HOME，启用 DeepSeek v41 图像归一化、Files API 直传与动态模型目录
  void setAttachmentContext(std::shared_ptr<compat::AttachmentStore> attachments,
                            std::filesystem::path dsh_home);
  bool hasAttachmentStore() const noexcept;
  void updateDeepSeekCatalogModels(const std::vector<compat::ModelDefinition>& models);
  void setOnCatalogUpdated(std::function<void()> cb);

  void registerProvider(std::shared_ptr<ILlmProvider> provider, bool prioritize = false);
  void unregisterProvider(std::string_view provider_id);
  void loadFromConfig(const compat::NativeUiConfig& cfg);

  std::shared_ptr<ILlmProvider> find(std::string_view provider_id) const;
  std::vector<ProviderInfo> listProviders() const;
  std::shared_ptr<account::DeepSeekAccountService> accountService() const noexcept { return account_; }

  // 判断当前路由请求是否实际采用 DeepSeek 账号令牌计费（供退出登录运行中警告判定）
  bool routeUsesAccountBilling(std::string_view provider_id) const;

  // 查找指定 provider+model 的完整定义（含 context_window / max_tokens / reasoning_efforts）
  std::optional<compat::ModelDefinition> findModelDefinition(
      std::string_view provider_id, std::string_view model_id) const;

  // 自动辅助路由候选可用性：DeepSeek 内置提供方需至少具备账号令牌或 API Key 凭据；其他提供方按目录存在即可。
  bool providerHasCredentials(std::string_view provider_id) const;

  // 协议请求体序列化辅助（公开用于单元测试与离线诊断）
  using OpenAiWireOptions = dsh::llm::OpenAiWireOptions;

  static nlohmann::json serializeDeepSeekMessagesBody(const GenerateRequest& req);
  static nlohmann::json serializeOpenAiCompletionsBody(
      const GenerateRequest& req,
      std::string_view wire_reasoning_effort = {},
      const OpenAiWireOptions& wire_opts = {});
  static nlohmann::json serializeOpenAiResponsesBody(
      const GenerateRequest& req,
      std::string_view wire_reasoning_effort = {},
      const OpenAiWireOptions& wire_opts = {});
  static nlohmann::json serializeAnthropicMessagesBody(
      const GenerateRequest& req, bool can_disable_reasoning = true);
  static nlohmann::json serializeGeminiBody(
      const GenerateRequest& req,
      std::string_view wire_reasoning_effort = {},
      bool can_disable_reasoning = true);

  // 流式 SSE 解析器（公开用于单元测试）
  static void parseOpenAiResponsesSseEvent(const net::SseEvent& ev,
                                           const ChunkCallback& on_chunk,
                                           OpenAiResponsesSseState& state);
  static void parseGeminiSseEvent(const net::SseEvent& ev,
                                  const ChunkCallback& on_chunk,
                                  GeminiSseState& state);

private:
  struct CatalogBridge;
  mutable std::shared_mutex mu_;
  std::shared_ptr<CatalogBridge> catalog_bridge_;
  std::shared_ptr<net::IHttpTransport> transport_;
  std::shared_ptr<compat::CredentialStore> credentials_;
  std::shared_ptr<account::DeepSeekAccountService> account_;
  std::shared_ptr<compat::AttachmentStore> attachments_;
  std::filesystem::path dsh_home_;
  std::shared_ptr<DsFilesService> files_service_;
  std::shared_ptr<DsModelsCatalog> models_catalog_;
  std::atomic<bool> deepseek_models_overridden_{false};
  std::function<void()> on_catalog_updated_;
  std::unordered_map<std::string, std::shared_ptr<ILlmProvider>> providers_;
  std::vector<std::string> provider_order_;
  std::unordered_map<std::string, std::vector<std::string>> provider_diagnostics_;
};

}  // namespace dsh::llm
