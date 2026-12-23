#pragma once

// provider_registry.cpp 拆分后的内部共享声明：AWS/Google 凭据链、子进程执行与 HTTP provider 工厂。
#include "llm/provider.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::llm::detail {

// 最小 AWS INI 读取后聚合出的 profile 字段（credentials 与 config 合并）。
struct AwsSharedProfile {
  bool found = false;
  std::string access_key;
  std::string secret_key;
  std::string session_token;
  std::string region;
  std::string role_arn;
  std::string source_profile;
  std::string role_session_name;
  std::string external_id;
  std::string credential_process;
  std::string web_identity_token_file;
  std::string credential_source;
  std::string sso_start_url;
  std::string sso_region;
  std::string sso_account_id;
  std::string sso_role_name;
  std::string sso_session;
  bool sso_session_found = false;
  bool sso_conflict = false;
};

struct AwsTemporaryCredential {
  std::string access_key;
  std::string secret_key;
  std::string session_token;
  int64_t expires_at = 0;  // UTC 秒；AWS/Google 临时凭据到期时间
};

// 临时凭据默认提前 60 秒刷新，避免请求签名时恰好过期。
inline constexpr int64_t kTokenRefreshSkewSeconds = 60;

// 基础文本、编码与告警辅助（provider_support.cpp）。
void upsertHeader(std::vector<std::pair<std::string, std::string>>& headers, std::string_view name,
                  std::string value);
std::string readTextFile(const std::filesystem::path& path);
std::string trimAsciiCopy(std::string_view text);
std::string formUrlEncode(std::string_view value);
std::string xmlTagText(std::string_view xml, std::string_view tag);
int64_t unixNowSeconds();
bool parseUtcDateTime(std::string_view text, int64_t& out);
std::string base64UrlNoPad(std::span<const uint8_t> bytes);
void warnOnce(const std::string& key, const std::string& message);
void eraseAnthropicCacheControl(nlohmann::json& body);
std::optional<int64_t> pickThinkingBudget(const compat::ThinkingBudgets& tb, std::string_view canonical_effort);
bool usesGeminiThinkingLevel(std::string_view model_id);
bool geminiRequiresToolCallId(std::string_view model_id);
// Azure 主机上的裸路径/错误路径归一为 /openai/v1。
std::string normalizeAzureBaseUrl(std::string base);

// RS256 服务账号签名（provider_crypto.cpp）。
std::optional<std::vector<uint8_t>> rsaSha256Sign(std::string_view pem, std::string_view message);

// 带超时/隔离环境的子进程执行（provider_exec.cpp）。
bool runShellCommandWithTimeout(const std::string& command, std::string& output, int64_t timeout_ms,
                                bool& timed_out,
                                const std::vector<std::pair<std::string, std::string>>& env = {});
bool runShellCommandWithEnv(const std::string& command,
                            const std::vector<std::pair<std::string, std::string>>& env,
                            std::string& output, int64_t timeout_ms = 0, bool* timed_out = nullptr);

// AWS 凭据链（provider_aws.cpp / provider_aws_sso.cpp）。
AwsSharedProfile loadAwsNamedProfile(const std::string& profile, const std::string& credentials_file,
                                     const std::string& config_file);
bool parseAwsTemporaryCredential(std::string_view body, AwsTemporaryCredential& out);
std::optional<AwsTemporaryCredential> lookupAwsCredentialCache(const std::string& source);
void rememberAwsCredential(const std::string& source, const AwsTemporaryCredential& credential);
std::string awsStsEndpoint(std::string_view region);
std::string awsServiceDomain(std::string_view region);
void signAwsRequest(net::HttpRequest& req, std::string_view access_key, std::string_view secret_key,
                    std::string_view session_token, std::string_view region, std::string_view service,
                    bool include_payload_hash = true);
Result<std::optional<AwsTemporaryCredential>> fetchAwsEcsContainerCredential(
    net::IHttpTransport& transport, std::stop_token stop,
    const std::function<std::string(std::string_view)>& resolve_auth_env);
Result<AwsTemporaryCredential> fetchAwsSsoCredential(
    net::IHttpTransport& transport, std::stop_token stop, const AwsSharedProfile& shared,
    const std::function<std::string(std::string_view)>& resolve_auth_env);
Result<std::optional<AwsTemporaryCredential>> resolveAwsProfileCredential(
    const std::string& profile_name,
    const std::function<AwsSharedProfile(const std::string&)>& load_profile,
    const std::function<std::string(std::string_view)>& resolve_auth_env,
    net::IHttpTransport* transport, std::stop_token stop);

// Google ADC（provider_google.cpp）。
std::optional<std::string> lookupGoogleAccessTokenCache(const std::string& source);
void rememberGoogleAccessToken(const std::string& source, std::string token, int64_t expires_at);
Result<std::string> awsExternalAccountSubjectToken(
    net::IHttpTransport* transport, std::stop_token stop, const nlohmann::json& source,
    const std::string& audience, const std::function<std::string(std::string_view)>& resolve_auth_env);
Result<std::string> googleExternalAccountExecutableSubject(const nlohmann::json& config,
                                                           const nlohmann::json& executable,
                                                           const std::string& audience,
                                                           const std::string& subject_type,
                                                           bool allow_executables);
std::string googleGceMetadataBaseUrl(const std::function<std::string(std::string_view)>& resolve_auth_env);
Result<std::string> googleGceMetadataToken(net::IHttpTransport* transport, std::stop_token stop,
                                           const std::function<std::string(std::string_view)>& resolve_auth_env,
                                           int64_t& expires_in);
Result<std::string> googleGceMetadataProjectId(net::IHttpTransport* transport, std::stop_token stop,
                                               const std::function<std::string(std::string_view)>& resolve_auth_env);

// HttpLlmProvider 定义在 provider_http.cpp，注册表只通过工厂与两个应用入口访问。
enum class DeepSeekAuthOrder : uint8_t {
  ApiKeyOnly = 0,
  PreferAccountThenApiKey,
  PreferApiKeyThenAccount,
};
std::shared_ptr<ILlmProvider> createHttpLlmProvider(
    compat::ModelRouteProfile profile,
    std::shared_ptr<net::IHttpTransport> transport,
    std::shared_ptr<compat::CredentialStore> credentials,
    std::shared_ptr<account::DeepSeekAccountService> account = nullptr,
    DeepSeekAuthOrder auth_order = DeepSeekAuthOrder::ApiKeyOnly,
    RetryPolicy retry = {},
    std::shared_ptr<compat::AttachmentStore> attachments = nullptr,
    std::filesystem::path dsh_home = {},
    std::shared_ptr<DsFilesService> files_service = nullptr,
    std::shared_ptr<DsModelsCatalog> models_catalog = nullptr,
    std::function<void(const std::vector<compat::ModelDefinition>&)> on_catalog_updated = nullptr);
void applyHttpProviderModels(ILlmProvider* provider, const std::vector<compat::ModelDefinition>& models);
void applyHttpProviderAttachmentContext(ILlmProvider* provider,
                                        std::shared_ptr<compat::AttachmentStore> attachments,
                                        std::filesystem::path dsh_home,
                                        std::shared_ptr<DsFilesService> files_service,
                                        std::shared_ptr<DsModelsCatalog> models_catalog);

}  // namespace dsh::llm::detail
