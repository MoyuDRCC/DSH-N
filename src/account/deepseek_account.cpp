#include "account/deepseek_account.h"

#include "account/loopback_callback.h"
#include "base/crypto.h"
#include "net/url.h"

#include <algorithm>
#include <chrono>
#include <thread>

namespace dsh::account {

namespace {

// 安全读取可能为 null 或类型不匹配的 JSON 字段，防止 nlohmann::json::type_error
std::string jsonStrOr(const nlohmann::json& j, const char* key, std::string_view def = {}) {
  if (!j.is_object()) return std::string(def);
  auto it = j.find(key);
  return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string(def);
}

int64_t jsonInt64Or(const nlohmann::json& j, const char* key, int64_t def = 0) noexcept {
  if (!j.is_object()) return def;
  auto it = j.find(key);
  if (it == j.end()) return def;
  if (it->is_number_integer()) return it->get<int64_t>();
  if (it->is_number_unsigned()) return static_cast<int64_t>(it->get<uint64_t>());
  return def;
}

}  // namespace

DeepSeekAccountService::DeepSeekAccountService(
    std::shared_ptr<net::IHttpTransport> transport,
    std::shared_ptr<compat::CredentialStore> credentials,
    std::string platform_origin,
    std::string inference_origin)
    : transport_(std::move(transport)),
      credentials_(std::move(credentials)),
      avatar_cache_dir_(credentials_ ? (credentials_->filePath().parent_path() / "cache")
                                     : std::filesystem::path{}),
      platform_origin_(stripTrailingSlashes(std::move(platform_origin))),
      inference_origin_(stripTrailingSlashes(std::move(inference_origin))) {
  syncFromCredentialsStore();
}

void DeepSeekAccountService::setOnStateChanged(std::function<void()> cb) {
  std::lock_guard lock(mu_);
  on_state_changed_ = std::move(cb);
}

void DeepSeekAccountService::setOnSessionExpired(std::function<void()> cb) {
  std::lock_guard lock(mu_);
  on_session_expired_ = std::move(cb);
}

void DeepSeekAccountService::notifyChanged() {
  std::function<void()> cb;
  {
    std::lock_guard lock(mu_);
    cb = on_state_changed_;
  }
  if (cb) cb();
}

bool DeepSeekAccountService::syncFromCredentialsStore() {
  auto tok = resolveAccountToken();
  const bool has_valid_grant = tok.ok() && tok.value().has_value() && !tok.value()->empty();
  bool changed = false;
  {
    std::lock_guard lock(mu_);
    if (state_.signed_in != has_valid_grant) {
      state_.signed_in = has_valid_grant;
      if (!has_valid_grant) {
        state_.profile.reset();
        state_.balance.reset();
        state_.local_avatar_path.clear();
        state_.loading_profile = false;
        state_.loading_balance = false;
      }
      changed = true;
    }
  }
  if (changed) notifyChanged();
  return has_valid_grant;
}

AccountSnapshot DeepSeekAccountService::snapshot() const {
  std::lock_guard lock(mu_);
  return state_;
}

Result<std::optional<SecretString>> DeepSeekAccountService::resolveAccountToken() const {
  if (!credentials_) return std::optional<SecretString>{std::nullopt};
  auto rec = credentials_->readGrantRecord(kAccountGrantKey);
  if (!rec) return rec.error();
  if (!rec.value().has_value()) return std::optional<SecretString>{std::nullopt};

  const auto& payload = *rec.value();
  const auto ver_it = payload.find("version");
  const auto iss_it = payload.find("issuer");
  const auto tok_it = payload.find("token");
  if (ver_it == payload.end() || ver_it->second != "1" ||
      iss_it == payload.end() || stripTrailingSlashes(iss_it->second) != platform_origin_ ||
      tok_it == payload.end() || !isValidTokenAscii(tok_it->second)) {
    return std::optional<SecretString>{std::nullopt};
  }
  return std::optional<SecretString>{SecretString(tok_it->second)};
}

bool DeepSeekAccountService::isOfficialInferenceUrl(std::string_view url) const {
  auto target = net::parseHttpUrl(url);
  auto official = net::parseHttpUrl(inference_origin_);
  if (!target || !official) return false;
  return target.value().scheme == official.value().scheme &&
         target.value().host == official.value().host &&
         target.value().port == official.value().port;
}

bool DeepSeekAccountService::invalidateIfTokenMatches(std::string_view rejected_token) {
  if (rejected_token.empty() || !credentials_) return false;
  auto current = resolveAccountToken();
  if (!current || !current.value().has_value()) return false;
  if (!crypto::constantTimeEquals(current.value()->expose(), rejected_token)) {
    return false;
  }

  (void)credentials_->deleteRecord(kAccountGrantKey);
  std::function<void()> expired_cb;
  {
    std::lock_guard lock(mu_);
    state_.signed_in = false;
    state_.profile.reset();
    state_.balance.reset();
    state_.local_avatar_path.clear();
    state_.loading_profile = false;
    state_.loading_balance = false;
    expired_cb = on_session_expired_;
  }
  if (expired_cb) expired_cb();
  notifyChanged();
  return true;
}

Result<nlohmann::json> DeepSeekAccountService::getAccountEndpoint(
    std::string_view path,
    std::string_view token,
    std::string_view ui_locale,
    std::stop_token stop) {
  if (!transport_) {
    return Error::make(ErrorDomain::Network, "NO_TRANSPORT", "HTTP transport unavailable");
  }
  auto unwrapped = getPlatformAccountEndpoint(*transport_, platform_origin_, path, token, ui_locale, stop);
  if (!unwrapped && unwrapped.error().code == "ACCOUNT_EXPIRED") {
    invalidateIfTokenMatches(token);
  }
  return unwrapped;
}

Result<std::string> DeepSeekAccountService::ensureDeviceId() {
  if (!credentials_) {
    return Error::make(ErrorDomain::Credential, "NO_CRED_STORE", "Credential store unavailable");
  }
  auto existing = credentials_->readGrantRecord(kDeviceGrantKey);
  if (!existing) return existing.error();
  if (existing.value().has_value()) {
    const auto it = existing.value()->find("id");
    if (it != existing.value()->end() && !it->second.empty()) {
      return it->second;
    }
  }
  const std::string new_id = crypto::randomUuidV4();
  compat::CredentialStore::GrantPayload payload{{"id", new_id}};
  auto wr = credentials_->writeGrantRecord(kDeviceGrantKey, payload);
  if (!wr) return wr.error();
  return new_id;
}

void DeepSeekAccountService::refreshDetails(std::string_view ui_locale, std::stop_token stop) {
  auto tok_res = resolveAccountToken();
  if (!tok_res || !tok_res.value().has_value() || tok_res.value()->empty()) {
    syncFromCredentialsStore();
    return;
  }
  const std::string token(tok_res.value()->expose());

  {
    std::lock_guard lock(mu_);
    state_.signed_in = true;
    state_.loading_profile = true;
    state_.loading_balance = true;
    state_.profile_error.clear();
    state_.balance_error.clear();
  }
  notifyChanged();

  auto prof_res = getAccountEndpoint("/auth-api/v0/users/current", token, ui_locale, stop);
  if (stop.stop_requested()) return;
  if (!prof_res) {
    if (prof_res.error().code == "ACCOUNT_EXPIRED") return;
    std::lock_guard lock(mu_);
    state_.loading_profile = false;
    state_.profile_error = prof_res.error().message;
  } else {
    auto parsed_prof = parseAccountProfileJson(prof_res.value());
    std::filesystem::path avatar_file;
    if (parsed_prof.has_value() && !parsed_prof->avatar_url.empty()) {
      avatar_file = fetchAndCacheAccountAvatar(transport_.get(), avatar_cache_dir_, parsed_prof->avatar_url, stop);
    }
    std::lock_guard lock(mu_);
    state_.loading_profile = false;
    if (parsed_prof.has_value()) {
      state_.profile = std::move(parsed_prof);
      state_.local_avatar_path = std::move(avatar_file);
    } else {
      state_.profile_error = "Invalid profile payload";
    }
  }
  notifyChanged();

  auto bal_res = getAccountEndpoint("/api/v0/users/get_user_summary", token, ui_locale, stop);
  if (stop.stop_requested()) return;
  if (!bal_res) {
    if (bal_res.error().code == "ACCOUNT_EXPIRED") return;
    std::lock_guard lock(mu_);
    state_.loading_balance = false;
    state_.balance_error = bal_res.error().message;
  } else {
    auto parsed_bal = parseAccountBalanceJson(bal_res.value());
    std::lock_guard lock(mu_);
    state_.loading_balance = false;
    if (parsed_bal.has_value()) state_.balance = std::move(parsed_bal);
    else state_.balance_error = "Invalid balance payload";
  }
  notifyChanged();
}

Result<void> DeepSeekAccountService::runSignIn(std::string_view attempt_id,
                                               std::string_view ui_locale,
                                               bool auto_open_browser,
                                               std::stop_token stop) {
  {
    std::lock_guard lock(mu_);
    state_.attempt_id = std::string(attempt_id);
    state_.sign_in_phase = SignInPhase::Initializing;
    state_.authorize_url.clear();
    state_.sign_in_error_code.clear();
  }
  notifyChanged();

  LoopbackCallbackServer callback_srv;
  auto srv_res = callback_srv.start();
  if (!srv_res) {
    {
      std::lock_guard lock(mu_);
      state_.sign_in_phase = SignInPhase::Failed;
      state_.sign_in_error_code = "network";
    }
    notifyChanged();
    return srv_res.error();
  }

  uint8_t verifier_bytes[32]{};
  uint8_t state_bytes[32]{};
  crypto::randomBytes(verifier_bytes);
  crypto::randomBytes(state_bytes);
  const std::string verifier = crypto::toBase64Url(verifier_bytes);
  const std::string state = crypto::toBase64Url(state_bytes);
  const std::string challenge = crypto::sha256Base64Url(verifier);
  const std::string redirect_uri = callback_srv.redirectUri();

  const nlohmann::json init_req = {
      {"code_challenge", challenge},
      {"code_challenge_method", "S256"},
      {"state", state},
      {"redirect_uri", redirect_uri},
      {"locale", wireLocale(ui_locale)},
      {"login_source", "desktop"},
  };

  auto init_res = postPlatformDshEndpoint(*transport_, platform_origin_, "auth_init", init_req, ui_locale, stop);
  if (!init_res) {
    {
      std::lock_guard lock(mu_);
      state_.sign_in_phase = stop.stop_requested() ? SignInPhase::Cancelled : SignInPhase::Failed;
      state_.sign_in_error_code = "no-response";
    }
    notifyChanged();
    return init_res.error();
  }

  const auto& init_data = init_res.value();
  const std::string authorize_url = jsonStrOr(init_data, "authorize_url");
  const std::string authorize_id = jsonStrOr(init_data, "authorize_id");
  const int64_t expires_in_sec = jsonInt64Or(init_data, "expires_in", 600);
  if (authorize_id.empty() || expires_in_sec <= 0 ||
      !startsWithExpectedOriginAndPath(authorize_url, platform_origin_, "/dsh/authorize")) {
    {
      std::lock_guard lock(mu_);
      state_.sign_in_phase = SignInPhase::Failed;
      state_.sign_in_error_code = "protocol";
    }
    notifyChanged();
    return Error::make(ErrorDomain::Format, "INVALID_AUTH_INIT", "Platform returned invalid authorize_url");
  }

  auto cancelRemoteAuthorize = [&]() {
    if (authorize_id.empty() || !transport_) return;
    // 在当前登录工作线程发送短超时取消通知，避免 detach 线程逃逸进程析构周期
    net::HttpRequest req;
    req.method = "POST";
    req.url = platform_origin_ + "/auth-api/v0/dsh/auth_cancel";
    req.headers = buildPlatformClientHeaders(ui_locale);
    req.headers.emplace_back("Content-Type", "application/json");
    req.headers.emplace_back("Accept", "application/json");
    req.body = nlohmann::json{{"authorize_id", authorize_id}, {"code_verifier", verifier}}.dump();
    req.connect_timeout_ms = 1'500;
    req.idle_timeout_ms = 2'000;
    req.allow_redirects = false;
    std::stop_source cancel_stop;
    (void)transport_->sendBuffered(req, cancel_stop.get_token(), 16'384);
  };

  {
    std::lock_guard lock(mu_);
    state_.sign_in_phase = SignInPhase::WaitingBrowser;
    state_.authorize_url = authorize_url;
  }
  notifyChanged();

  if (auto_open_browser) {
    (void)openExternalHttpsUrl(authorize_url);
  }

  const int64_t wait_ms = std::clamp<int64_t>(expires_in_sec * 1000, 10'000, 600'000);
  auto code_res = callback_srv.waitForCode(state, wait_ms, stop);
  if (!code_res) {
    callback_srv.respondNoContent();
    cancelRemoteAuthorize();
    const bool expired = (code_res.error().code == "AUTH_EXPIRED");
    {
      std::lock_guard lock(mu_);
      if (stop.stop_requested()) {
        state_.sign_in_phase = SignInPhase::Cancelled;
      } else if (expired) {
        state_.sign_in_phase = SignInPhase::Expired;
        state_.sign_in_error_code = "expired";
      } else {
        state_.sign_in_phase = SignInPhase::Failed;
        state_.sign_in_error_code = "protocol";
      }
    }
    notifyChanged();
    return code_res.error();
  }

  {
    std::lock_guard lock(mu_);
    state_.sign_in_phase = SignInPhase::Exchanging;
  }
  notifyChanged();

  auto dev_id = ensureDeviceId();
  if (!dev_id) {
    callback_srv.respondNoContent();
    cancelRemoteAuthorize();
    {
      std::lock_guard lock(mu_);
      state_.sign_in_phase = SignInPhase::Failed;
      state_.sign_in_error_code = "storage";
    }
    notifyChanged();
    return dev_id.error();
  }

  const nlohmann::json exch_req = {
      {"code", code_res.value()},
      {"code_verifier", verifier},
      {"redirect_uri", redirect_uri},
      {"device_id", dev_id.value()},
      {"device_model", deviceModelString()},
      {"os_version", deviceOsVersionString()},
  };
  auto exch_res = postPlatformDshEndpoint(*transport_, platform_origin_, "auth_exchange", exch_req, ui_locale, stop);
  if (!exch_res) {
    callback_srv.respondNoContent();
    cancelRemoteAuthorize();
    {
      std::lock_guard lock(mu_);
      state_.sign_in_phase = stop.stop_requested() ? SignInPhase::Cancelled : SignInPhase::Failed;
      state_.sign_in_error_code = "network";
    }
    notifyChanged();
    return exch_res.error();
  }

  const auto& exch_data = exch_res.value();
  const std::string token = jsonStrOr(exch_data, "token");
  const std::string authorized_url = jsonStrOr(exch_data, "authorized_url");
  if (!isValidTokenAscii(token) ||
      !startsWithExpectedOriginAndPath(authorized_url, platform_origin_, "/dsh/authorized")) {
    callback_srv.respondNoContent();
    {
      std::lock_guard lock(mu_);
      state_.sign_in_phase = SignInPhase::Failed;
      state_.sign_in_error_code = "protocol";
    }
    notifyChanged();
    return Error::make(ErrorDomain::Format, "INVALID_AUTH_EXCHANGE", "Platform returned invalid token or redirect");
  }

  {
    std::lock_guard lock(mu_);
    state_.sign_in_phase = SignInPhase::Committing;
  }
  notifyChanged();

  compat::CredentialStore::GrantPayload grant_payload{
      {"version", "1"},
      {"token", token},
      {"issuer", platform_origin_},
  };
  auto commit_res = credentials_->writeGrantRecord(kAccountGrantKey, grant_payload);
  if (!commit_res) {
    callback_srv.respondNoContent();
    {
      std::lock_guard lock(mu_);
      state_.sign_in_phase = SignInPhase::Failed;
      state_.sign_in_error_code = "storage";
    }
    notifyChanged();
    return commit_res.error();
  }

  const std::string completion_url = appendQueryParam(authorized_url, "login_source", "desktop");
  callback_srv.respondRedirect(completion_url);

  std::optional<AccountProfile> init_prof;
  if (exch_data.contains("user")) {
    init_prof = parseAccountProfileJson(exch_data["user"]);
  }

  {
    std::lock_guard lock(mu_);
    state_.signed_in = true;
    state_.sign_in_phase = SignInPhase::Succeeded;
    state_.authorize_url.clear();
    state_.sign_in_error_code.clear();
    if (init_prof.has_value()) state_.profile = std::move(init_prof);
  }
  notifyChanged();

  refreshDetails(ui_locale, stop);
  return Result<void>::success();
}

void DeepSeekAccountService::clearSignInAttemptState() {
  {
    std::lock_guard lock(mu_);
    state_.sign_in_phase = SignInPhase::Idle;
    state_.attempt_id.clear();
    state_.authorize_url.clear();
    state_.sign_in_error_code.clear();
  }
  notifyChanged();
}

Result<void> DeepSeekAccountService::signOut(std::string_view ui_locale, std::stop_token stop) {
  std::string captured_token;
  if (auto tok = resolveAccountToken(); tok && tok.value().has_value()) {
    captured_token = std::string(tok.value()->expose());
  }

  auto del_res = credentials_->deleteRecord(kAccountGrantKey);
  if (!del_res) return del_res.error();

  {
    std::lock_guard lock(mu_);
    state_.signed_in = false;
    state_.profile.reset();
    state_.balance.reset();
    state_.local_avatar_path.clear();
    state_.loading_profile = false;
    state_.loading_balance = false;
    state_.sign_in_phase = SignInPhase::Idle;
    state_.authorize_url.clear();
  }
  notifyChanged();

  // 远端吊销最多重试 2 次，失败不恢复本地已移除的授权
  if (!captured_token.empty() && transport_) {
    net::HttpRequest req;
    req.method = "POST";
    req.url = platform_origin_ + "/auth-api/v0/users/logout";
    req.headers = buildPlatformClientHeaders(ui_locale);
    req.headers.emplace_back(std::string(kAccountTokenHeader), captured_token);
    req.connect_timeout_ms = 8'000;
    req.idle_timeout_ms = 10'000;
    req.allow_redirects = false;

    for (int attempt = 0; attempt <= 2; ++attempt) {
      if (stop.stop_requested()) break;
      if (attempt > 0) {
        int64_t wait_ms = 500LL * (1LL << (attempt - 1));
        while (wait_ms > 0 && !stop.stop_requested()) {
          const int64_t slice = std::min<int64_t>(wait_ms, 50);
          std::this_thread::sleep_for(std::chrono::milliseconds(slice));
          wait_ms -= slice;
        }
        if (stop.stop_requested()) break;
      }
      auto res = transport_->sendBuffered(req, stop, 16'384);
      if (res && unwrapPlatformEnvelopeJson(res.value().first.status_code, res.value().second, true).ok()) {
        break;
      }
    }
  }
  return Result<void>::success();
}

}  // namespace dsh::account
