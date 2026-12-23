#pragma once

// HttpLlmProvider 的类定义与跨编译单元共享状态（generateStream 分阶段实现共用）。
#include "llm/provider_internal.h"
#include "llm/provider_catalog.h"
#include "llm/protocol_wire.h"
#include "llm/provider_login.h"
#include "llm/extended_protocols.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::llm::detail {

// 凭据解析阶段的跨阶段结果（generateStream 鉴权阶段产出，请求构建与重试阶段消费）。
struct HttpAuthState {
  bool used_account_token = false;
  SecretString resolved_secret;
  std::string resolved_env_ref;  // 实际命中的凭据引用名（决定 Anthropic 令牌走 Bearer 还是 x-api-key）
  bool used_oauth_grant = false;
  bool used_aws_sigv4 = false;
  bool skip_aws_auth = false;
  bool used_google_adc = false;
  std::string google_adc_token;
  std::string aws_access_key;
  std::string aws_secret_key;
  std::string aws_session_token;
  std::string codex_account_id;
  std::vector<std::pair<std::string, std::string>> auth_headers;
  bool anthropic_oauth_beta = false;
  bool is_official_ds = false;
};

class HttpLlmProvider final : public ILlmProvider {
public:
  HttpLlmProvider(compat::ModelRouteProfile profile,
                  std::shared_ptr<net::IHttpTransport> transport,
                  std::shared_ptr<compat::CredentialStore> credentials,
                  std::shared_ptr<account::DeepSeekAccountService> account = nullptr,
                  DeepSeekAuthOrder auth_order = DeepSeekAuthOrder::ApiKeyOnly,
                  RetryPolicy retry = {},
                  std::shared_ptr<compat::AttachmentStore> attachments = nullptr,
                  std::filesystem::path dsh_home = {},
                  std::shared_ptr<DsFilesService> files_service = nullptr,
                  std::shared_ptr<DsModelsCatalog> models_catalog = nullptr,
                  std::function<void(const std::vector<compat::ModelDefinition>&)> on_catalog_updated = nullptr)
      : profile_(std::move(profile)),
        transport_(std::move(transport)),
        credentials_(std::move(credentials)),
        account_(std::move(account)),
        auth_order_(auth_order),
        retry_(std::move(retry)),
        attachments_(std::move(attachments)),
        dsh_home_(std::move(dsh_home)),
        files_service_(std::move(files_service)),
        models_catalog_(std::move(models_catalog)),
        on_catalog_updated_(std::move(on_catalog_updated)) {}

  void setModels(std::vector<compat::ModelDefinition> models) {
    std::unique_lock lk(models_mu_);
    profile_.models = std::move(models);
  }

  void setAttachmentContext(std::shared_ptr<compat::AttachmentStore> attachments,
                            std::filesystem::path dsh_home,
                            std::shared_ptr<DsFilesService> files_service,
                            std::shared_ptr<DsModelsCatalog> models_catalog) {
    std::unique_lock lk(models_mu_);
    attachments_ = std::move(attachments);
    dsh_home_ = std::move(dsh_home);
    files_service_ = std::move(files_service);
    models_catalog_ = std::move(models_catalog);
  }

  ProviderInfo info() const override {
    std::shared_lock lk(models_mu_);
    ProviderInfo pi;
    pi.id = profile_.provider_id;
    pi.display_name = profile_.display_name.empty() ? profile_.provider_id : profile_.display_name;
    pi.protocol = profile_.protocol;
    pi.models = profile_.models;
    if (!profile_.models.empty() && profile_.models.front().context_window > 0) {
      pi.default_context_window = profile_.models.front().context_window;
    }
    return pi;
  }

  RetryPolicy retryPolicy() const override { return retry_; }

  bool supportsDeepSeekSessionLogUpload() const noexcept override {
    return profile_.protocol == "deepseek-messages" &&
           detail::isOfficialDeepSeekHttpsUrl(profile_.base_url);
  }

  Result<void> generateStream(const GenerateRequest& req,
                              const ChunkCallback& on_chunk,
                              std::stop_token stop) override;

private:
  std::string resolveAuthEnv(std::string_view name) const;
  AwsSharedProfile loadAwsProfileByName(const std::string& profile_name) const;
  AwsSharedProfile loadAwsProfile() const;
  Result<void> resolveAuth(const std::string& wire_protocol,
                           const std::string& endpoint,
                           const CatalogProviderSpec* catalog_provider,
                           bool is_azure_responses,
                           bool is_deepseek_messages,
                           bool is_gemini_proto,
                           bool is_codex_proto,
                           bool vertex_use_adc,
                           const std::string& vertex_adc_path,
                           const nlohmann::json& vertex_adc_json,
                           std::stop_token stop,
                           HttpAuthState& auth);
  Result<void> runStreamAttempts(
      const GenerateRequest& effective_req,
      const ChunkCallback& on_chunk,
      net::HttpRequest& http_req,
      const std::function<Result<void>(bool)>& buildAttemptHttpRequest,
      const std::string& wire_protocol,
      const HttpAuthState& auth,
      bool is_deepseek_messages,
      bool is_official_ds,
      bool is_messages_proto,
      bool is_gemini_proto,
      bool is_vertex_proto,
      bool is_responses_proto,
      bool is_codex_proto,
      bool is_mistral_proto,
      bool is_pi_messages_proto,
      bool is_interactions_proto,
      bool is_bedrock_proto,
      const std::shared_ptr<DsFilesService>& cur_files,
      const std::vector<std::pair<std::string, std::string>>& used_variant_file_pairs,
      std::stop_token stop);
  mutable std::shared_mutex models_mu_;
  compat::ModelRouteProfile profile_;
  std::shared_ptr<net::IHttpTransport> transport_;
  std::shared_ptr<compat::CredentialStore> credentials_;
  std::shared_ptr<account::DeepSeekAccountService> account_;
  DeepSeekAuthOrder auth_order_ = DeepSeekAuthOrder::ApiKeyOnly;
  RetryPolicy retry_;
  std::shared_ptr<compat::AttachmentStore> attachments_;
  std::filesystem::path dsh_home_;
  std::shared_ptr<DsFilesService> files_service_;
  std::shared_ptr<DsModelsCatalog> models_catalog_;
  std::function<void(const std::vector<compat::ModelDefinition>&)> on_catalog_updated_;
};
}  // namespace dsh::llm::detail
