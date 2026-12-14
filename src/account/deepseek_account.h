#pragma once

#include "account/deepseek_auth_api.h"
#include "compat/credentials.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

namespace dsh::account {

enum class SignInPhase : uint8_t {
  Idle = 0,
  Initializing,
  WaitingBrowser,
  Exchanging,
  Committing,
  Succeeded,
  Cancelled,
  Expired,
  Failed,
};

struct AccountSnapshot {
  bool signed_in = false;
  bool loading_profile = false;
  bool loading_balance = false;
  std::optional<AccountProfile> profile;
  std::optional<AccountBalance> balance;
  std::filesystem::path local_avatar_path;
  std::string profile_error;
  std::string balance_error;

  SignInPhase sign_in_phase = SignInPhase::Idle;
  std::string attempt_id;
  std::string authorize_url;
  std::string sign_in_error_code;
};

// 官方账号认证服务状态机：
// - PKCE S256 浏览器授权码流程 + 本地 127.0.0.1 环回 /oauth/callback 换票
// - ~/.dsh/.credentials.yaml records 兼容存储
// - 账号资料与钱包余额查询、推理端 x-dsh-auth-token 失效自动清理与远端登出吊销
class DeepSeekAccountService {
public:
  DeepSeekAccountService(std::shared_ptr<net::IHttpTransport> transport,
                         std::shared_ptr<compat::CredentialStore> credentials,
                         std::string platform_origin = std::string(kDefaultPlatformOrigin),
                         std::string inference_origin = std::string(kDefaultInferenceOrigin));

  const std::string& platformOrigin() const noexcept { return platform_origin_; }
  const std::string& inferenceOrigin() const noexcept { return inference_origin_; }

  void setOnStateChanged(std::function<void()> cb);
  void setOnSessionExpired(std::function<void()> cb);

  bool syncFromCredentialsStore();
  AccountSnapshot snapshot() const;

  Result<std::optional<SecretString>> resolveAccountToken() const;
  bool isOfficialInferenceUrl(std::string_view url) const;

  static bool isTokenUnauthorizedResponse(int status_code, std::string_view body) {
    return isAccountTokenUnauthorized(status_code, body);
  }

  bool invalidateIfTokenMatches(std::string_view rejected_token);

  void refreshDetails(std::string_view ui_locale, std::stop_token stop);

  Result<void> runSignIn(std::string_view attempt_id,
                         std::string_view ui_locale,
                         bool auto_open_browser,
                         std::stop_token stop);

  void clearSignInAttemptState();
  Result<void> signOut(std::string_view ui_locale, std::stop_token stop = {});

  static Result<nlohmann::json> unwrapPlatformEnvelope(int status_code,
                                                       std::string_view raw_body,
                                                       bool sent_account_token) {
    return unwrapPlatformEnvelopeJson(status_code, raw_body, sent_account_token);
  }
  static std::optional<AccountProfile> parseProfilePayload(const nlohmann::json& biz_data) {
    return parseAccountProfileJson(biz_data);
  }
  static std::optional<AccountBalance> parseBalancePayload(const nlohmann::json& biz_data) {
    return parseAccountBalanceJson(biz_data);
  }
  static std::string formatBalance(std::string_view amount, std::string_view currency) {
    return formatAccountBalance(amount, currency);
  }

private:
  void notifyChanged();
  Result<std::string> ensureDeviceId();
  Result<nlohmann::json> getAccountEndpoint(std::string_view path,
                                            std::string_view token,
                                            std::string_view ui_locale,
                                            std::stop_token stop);

  std::shared_ptr<net::IHttpTransport> transport_;
  std::shared_ptr<compat::CredentialStore> credentials_;
  std::filesystem::path avatar_cache_dir_;
  std::string platform_origin_;
  std::string inference_origin_;

  mutable std::mutex mu_;
  AccountSnapshot state_;
  std::function<void()> on_state_changed_;
  std::function<void()> on_session_expired_;
};

}  // namespace dsh::account
