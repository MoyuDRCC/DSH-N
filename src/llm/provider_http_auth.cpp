#include "llm/provider_internal.h"
#include "llm/protocol_wire.h"
#include "llm/provider_catalog.h"
#include "llm/provider_login.h"
#include "llm/extended_protocols.h"

#include "account/client_identity.h"
#include "base/crypto.h"
#include "base/log.h"
#include "llm/deepseek/image_normalizer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdint>
#include <ctime>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "base/utf.h"

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <cerrno>
#  include <csignal>
#  include <poll.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif
#include "llm/provider_http_internal.h"

namespace dsh::llm::detail {

std::string HttpLlmProvider::resolveAuthEnv(std::string_view name) const {
  if (name.empty()) return {};
  const std::string key(name);
  if (credentials_) {
    auto cred = credentials_->resolve(key);
    if (cred && cred.value().has_value() && !cred.value()->secret.empty()) {
      return std::string(cred.value()->secret.expose());
    }
  }
  // Bedrock / Vertex 的 api-key 记录可携带 env 映射（AWS_PROFILE、GOOGLE_CLOUD_PROJECT 等）；
  // pi-ai 的对应 provider 把 credential.env 放在 ambient 环境之前（如 credential?.env?.AWS_PROFILE ?? env）。
  if (credentials_ && (profile_.provider_id == "amazon-bedrock" || profile_.provider_id == "google-vertex")) {
    auto rec_env = credentials_->readApiKeyRecordEnv("llm-pi-ai/" + profile_.provider_id);
    if (rec_env) {
      for (const auto& kv : rec_env.value()) {
        if (kv.first == key) return kv.second;
      }
    } else {
      DSH_LOG_WARN("llm", "Provider=" + profile_.provider_id + " api-key record env read failed: " +
                              rec_env.error().message);
    }
  }
  const char* value = std::getenv(key.c_str());
  return value != nullptr ? std::string(value) : std::string{};
}

// AWS_PROFILE 的共享凭据/config（凭证链在显式 AWS_PROFILE 时跳过 env AK/SK，与 AWS SDK 一致）。
AwsSharedProfile HttpLlmProvider::loadAwsProfileByName(const std::string& profile_name) const {
  std::string home = resolveAuthEnv("USERPROFILE");
  if (home.empty()) home = resolveAuthEnv("HOME");
  const std::filesystem::path base = home.empty() ? std::filesystem::path{} : std::filesystem::path(home) / ".aws";
  std::string cred_file = resolveAuthEnv("AWS_SHARED_CREDENTIALS_FILE");
  std::string config_file = resolveAuthEnv("AWS_CONFIG_FILE");
  if (cred_file.empty() && !base.empty()) cred_file = (base / "credentials").string();
  if (config_file.empty() && !base.empty()) config_file = (base / "config").string();
  return loadAwsNamedProfile(profile_name, cred_file, config_file);
}

AwsSharedProfile HttpLlmProvider::loadAwsProfile() const {
  return loadAwsProfileByName(resolveAuthEnv("AWS_PROFILE"));
}

Result<void> HttpLlmProvider::resolveAuth(const std::string& wire_protocol,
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
                                          HttpAuthState& auth) {
  bool& used_account_token = auth.used_account_token;
  SecretString& resolved_secret = auth.resolved_secret;
  std::string& resolved_env_ref = auth.resolved_env_ref;
  bool& used_oauth_grant = auth.used_oauth_grant;
  bool& used_aws_sigv4 = auth.used_aws_sigv4;
  bool& skip_aws_auth = auth.skip_aws_auth;
  bool& used_google_adc = auth.used_google_adc;
  std::string& google_adc_token = auth.google_adc_token;
  std::string& aws_access_key = auth.aws_access_key;
  std::string& aws_secret_key = auth.aws_secret_key;
  std::string& aws_session_token = auth.aws_session_token;
  std::string& codex_account_id = auth.codex_account_id;
  std::vector<std::pair<std::string, std::string>>& auth_headers = auth.auth_headers;
  bool& anthropic_oauth_beta = auth.anthropic_oauth_beta;
  bool& is_official_ds = auth.is_official_ds;
  is_official_ds = (account_ != nullptr && account_->isOfficialInferenceUrl(endpoint));
  auto resolveAuthEnv = [this](std::string_view name) { return this->resolveAuthEnv(name); };
  auto loadAwsProfileByName = [this](const std::string& profile_name) {
    return this->loadAwsProfileByName(profile_name);
  };
  auto loadAwsProfile = [this]() { return this->loadAwsProfile(); };

    // 对齐原版 deepseek-auth：先行解析鉴权头（同时服务于 Files API 预上传与 /models 动态目录刷新）
    const bool allow_account_here = (auth_order_ != DeepSeekAuthOrder::ApiKeyOnly && is_official_ds);

    auto tryResolveAccount = [&]() -> Result<bool> {
      if (!allow_account_here) return false;
      auto tok = account_->resolveAccountToken();
      if (!tok) return tok.error();
      if (tok.value().has_value() && !tok.value()->empty()) {
        resolved_secret = std::move(*tok.value());
        used_account_token = true;
        return true;
      }
      return false;
    };

    auto tryResolveOneRef = [&](std::string_view ref) -> Result<bool> {
      if (!credentials_ || ref.empty()) return false;
      auto cred_res = credentials_->resolve(ref);
      if (!cred_res) return cred_res.error();
      if (cred_res.value().has_value() && !cred_res.value()->secret.empty()) {
        resolved_secret = std::move(cred_res.value()->secret);
        resolved_env_ref = std::string(ref);
        used_account_token = false;
        return true;
      }
      return false;
    };
    auto tryResolveApiKey = [&]() -> Result<bool> {
      if (!credentials_) return false;
      // 解析顺序对齐 pi-ai auth/resolve.js：已存凭据（records 里的 OAuth grant）优先，
      // 只有没有存储时才查 env / api-key 引用；否则环境里的 key 会静默遮蔽刚登录的 OAuth。
      if (profile_.provider_id == "github-copilot" || profile_.provider_id == "openai-codex" ||
          profile_.provider_id == "xai" || profile_.provider_id == "kimi-coding" ||
          profile_.provider_id == "openrouter" || profile_.provider_id == "meta" ||
          profile_.provider_id == "anthropic" || profile_.provider_id == "radius") {
        auto access = oauthGrantAccessToken(*credentials_, profile_.provider_id, transport_.get(), stop);
        if (!access) return access.error();
        if (access.value().has_value()) {
          resolved_secret = SecretString(*access.value());
          resolved_env_ref.clear();
          used_account_token = false;
          used_oauth_grant = true;
          return true;
        }
      }
      // 交互式 api-key 登录写入的 kind: api-key 记录（records.llm-pi-ai/<provider>）也属于已存凭据，
      // 同样排在 env 引用之前（pi-ai resolve：credential 的 key 优先于环境变量）。
      {
        auto key_rec = credentials_->readApiKeyRecord("llm-pi-ai/" + profile_.provider_id);
        if (!key_rec) return key_rec.error();
        if (key_rec.value().has_value() && !key_rec.value()->empty()) {
          resolved_secret = SecretString(*key_rec.value());
          resolved_env_ref.clear();
          used_account_token = false;
          return true;
        }
      }
      // 显式凭据引用优先，其次按 provider-data 顺序尝试目录回退变量，使 env_fallbacks 真正参与运行期解析。
      if (!profile_.api_key_env.empty()) {
        auto ok = tryResolveOneRef(profile_.api_key_env);
        if (!ok || ok.value()) return ok;
      }
      if (catalog_provider != nullptr) {
        for (const auto& ref : catalog_provider->credential_envs) {
          if (ref == profile_.api_key_env) continue;
          auto ok = tryResolveOneRef(ref);
          if (!ok || ok.value()) return ok;
        }
      }
      return false;
    };

    auto tryResolveRefValue = [&](std::string_view ref, std::string& out) -> Result<bool> {
      if (!credentials_ || ref.empty()) return false;
      auto cred = credentials_->resolve(ref);
      if (!cred) return cred.error();
      if (cred.value().has_value() && !cred.value()->secret.empty()) {
      out = std::string(cred.value()->secret.expose());
        return true;
      }
      return false;
    };
    if (vertex_use_adc) {
      used_google_adc = true;
      google_adc_token = resolveAuthEnv("GOOGLE_OAUTH_ACCESS_TOKEN");
      if (google_adc_token.empty() && vertex_adc_json.is_object()) {
        const std::string adc_cache_source =
            "google-adc|" + vertex_adc_path + "|" + jsonStrOr(vertex_adc_json, "type");
        if (auto cached = lookupGoogleAccessTokenCache(adc_cache_source)) google_adc_token = *cached;
        if (google_adc_token.empty()) {
        auto base64UrlString = [](std::string_view value) {
          return crypto::toBase64Url(std::span<const uint8_t>(
              reinterpret_cast<const uint8_t*>(value.data()), value.size()));
        };
        const std::string type = jsonStrOr(vertex_adc_json, "type");
        const int64_t adc_now = unixNowSeconds();
        int64_t adc_expires_at = 0;
        std::string token_uri = jsonStrOr(vertex_adc_json, "token_uri");
        if (token_uri.empty()) token_uri = "https://oauth2.googleapis.com/token";
        net::HttpRequest token_req;
        token_req.method = "POST";
        token_req.url = token_uri;
        token_req.headers.emplace_back("Accept", "application/json");
        token_req.headers.emplace_back("Content-Type", "application/x-www-form-urlencoded");
        token_req.connect_timeout_ms = 8'000;
        token_req.idle_timeout_ms = 12'000;
        token_req.allow_redirects = false;
        bool recognized = true;
        if (type == "service_account") {
          const std::string client_email = jsonStrOr(vertex_adc_json, "client_email");
          const std::string private_key = jsonStrOr(vertex_adc_json, "private_key");
          if (client_email.empty() || private_key.empty()) {
            return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                               "Google service account credentials are missing client_email or private_key", false);
          }
          nlohmann::json header = {{"alg", "RS256"}, {"typ", "JWT"}};
          const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                                  std::chrono::system_clock::now().time_since_epoch()).count();
          nlohmann::json claims = {
              {"iss", client_email},
              {"scope", "https://www.googleapis.com/auth/cloud-platform"},
              {"aud", token_uri},
              {"iat", now},
              {"exp", now + 3600}};
          const std::string signing_input =
              base64UrlString(header.dump()) + "." + base64UrlString(claims.dump());
          const auto signature = rsaSha256Sign(private_key, signing_input);
          if (!signature.has_value()) {
            return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                               "Google service account private_key could not be parsed for RSA signing", false);
          }
          const std::string assertion =
              signing_input + "." + base64UrlString(std::string_view(
                  reinterpret_cast<const char*>(signature->data()), signature->size()));
          token_req.body = "grant_type=" + formUrlEncode("urn:ietf:params:oauth:grant-type:jwt-bearer") +
                           "&assertion=" + formUrlEncode(assertion);
        } else if (type == "authorized_user") {
          const std::string client_id = jsonStrOr(vertex_adc_json, "client_id");
          const std::string client_secret = jsonStrOr(vertex_adc_json, "client_secret");
          const std::string refresh_token = jsonStrOr(vertex_adc_json, "refresh_token");
          if (client_id.empty() || client_secret.empty() || refresh_token.empty()) {
            return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                               "Google authorized_user credentials are missing client_id, client_secret or refresh_token", false);
          }
          token_req.body = "grant_type=refresh_token&client_id=" + formUrlEncode(client_id) +
                           "&client_secret=" + formUrlEncode(client_secret) +
                           "&refresh_token=" + formUrlEncode(refresh_token);
        } else if (type == "external_account") {
          const std::string token_url = jsonStrOr(vertex_adc_json, "token_url");
          const std::string audience = jsonStrOr(vertex_adc_json, "audience");
          const std::string subject_type = jsonStrOr(vertex_adc_json, "subject_token_type");
          if (token_url.empty() || audience.empty() || subject_type.empty() ||
              !vertex_adc_json.contains("credential_source") ||
              !vertex_adc_json["credential_source"].is_object()) {
            return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                               "Google external_account credentials are incomplete", false);
          }
          const auto& source = vertex_adc_json["credential_source"];
          auto extractSubject = [&](const std::string& raw) -> std::string {
            if (vertex_adc_json.contains("format") && vertex_adc_json["format"].is_object() &&
                jsonStrOr(vertex_adc_json["format"], "type") == "json") {
              const auto doc = nlohmann::json::parse(raw.begin(), raw.end(), nullptr, false);
              const std::string field = jsonStrOr(vertex_adc_json["format"], "subject_token_field_name");
              return doc.is_object() && !field.empty() ? jsonStrOr(doc, field.c_str()) : std::string{};
            }
            return trimAsciiCopy(raw);
          };
          std::string subject;
          if (vertex_adc_json["credential_source"].contains("file") &&
              vertex_adc_json["credential_source"]["file"].is_string()) {
            subject = extractSubject(readTextFile(jsonStrOr(source, "file")));
          } else if (source.contains("environment_id") && source["environment_id"].is_string()) {
            auto subject_or = awsExternalAccountSubjectToken(transport_.get(), stop, source, audience, resolveAuthEnv);
            if (!subject_or) return subject_or.error();
            subject = std::move(subject_or.value());
          } else if (source.contains("executable") && source["executable"].is_object()) {
            auto subject_or = googleExternalAccountExecutableSubject(
                vertex_adc_json, source["executable"], audience, subject_type,
                resolveAuthEnv("GOOGLE_EXTERNAL_ACCOUNT_ALLOW_EXECUTABLES") == "1");
            if (!subject_or) return subject_or.error();
            subject = std::move(subject_or.value());
          } else if (source.contains("url") && source["url"].is_string() && transport_) {
            net::HttpRequest source_req;
            source_req.method = "GET";
            source_req.url = jsonStrOr(source, "url");
            if (source.contains("headers") && source["headers"].is_object()) {
              for (auto it = source["headers"].begin(); it != source["headers"].end(); ++it) {
                if (it.value().is_string()) source_req.headers.emplace_back(it.key(), it.value().get<std::string>());
              }
            }
            source_req.connect_timeout_ms = 8'000;
            source_req.idle_timeout_ms = 12'000;
            source_req.allow_redirects = false;
            auto source_res = transport_->sendBuffered(source_req, stop, 512u * 1024u);
            if (!source_res) return source_res.error();
            if (source_res.value().first.status_code < 200 || source_res.value().first.status_code >= 300) {
              return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                                 "Google external_account subject token endpoint answered " +
                                     std::to_string(source_res.value().first.status_code), false);
            }
            subject = extractSubject(source_res.value().second);
          }
          if (subject.empty()) {
            return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                               "Google external_account subject token is unavailable", false);
          }
          token_req.url = token_url;
          token_req.body = "grant_type=" + formUrlEncode("urn:ietf:params:oauth:grant-type:token-exchange") +
                           "&audience=" + formUrlEncode(audience) +
                           "&scope=" + formUrlEncode("https://www.googleapis.com/auth/cloud-platform") +
                           "&requested_token_type=" +
                           formUrlEncode("urn:ietf:params:oauth:token-type:access_token") +
                           "&subject_token_type=" + formUrlEncode(subject_type) +
                           "&subject_token=" + formUrlEncode(subject);
        } else {
          recognized = false;
        }
        if (recognized) {
          if (!transport_) {
            return Error::make(ErrorDomain::Credential, "MISSING_CREDENTIAL",
                               "Google ADC requires an HTTP transport to exchange credentials", false);
          }
          auto token_res = transport_->sendBuffered(token_req, stop, 512u * 1024u);
          if (!token_res) return token_res.error();
          if (token_res.value().first.status_code < 200 || token_res.value().first.status_code >= 300) {
            return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_TOKEN_FAILED",
                               "Google token endpoint answered " +
                                   std::to_string(token_res.value().first.status_code), false);
          }
          const auto doc = nlohmann::json::parse(token_res.value().second.begin(),
                                                 token_res.value().second.end(), nullptr, false);
          if (!doc.is_object()) {
            return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_TOKEN_FAILED",
                               "Google token endpoint did not return JSON", false);
          }
          google_adc_token = jsonStrOr(doc, "access_token");
          int64_t expires_in = 3600;
          if (auto it = doc.find("expires_in"); it != doc.end() && it->is_number()) {
            expires_in = static_cast<int64_t>(it->get<double>());
          }
          adc_expires_at = adc_now + expires_in;
          // external_account 若声明 service_account_impersonation_url，再用联邦令牌换取目标服务账号的 access token。
          const std::string impersonation_url = jsonStrOr(vertex_adc_json, "service_account_impersonation_url");
          if (type == "external_account" && !google_adc_token.empty() && !impersonation_url.empty()) {
            net::HttpRequest imp_req;
            imp_req.method = "POST";
            imp_req.url = impersonation_url;
            imp_req.headers.emplace_back("Accept", "application/json");
            imp_req.headers.emplace_back("Content-Type", "application/json");
            imp_req.headers.emplace_back("Authorization", "Bearer " + google_adc_token);
            imp_req.body = nlohmann::json{{"scope", nlohmann::json::array({"https://www.googleapis.com/auth/cloud-platform"})},
                                         {"lifetime", "3600s"}}.dump();
            imp_req.connect_timeout_ms = 8'000;
            imp_req.idle_timeout_ms = 12'000;
            imp_req.allow_redirects = false;
            auto imp_res = transport_->sendBuffered(imp_req, stop, 512u * 1024u);
            if (!imp_res) return imp_res.error();
            if (imp_res.value().first.status_code < 200 || imp_res.value().first.status_code >= 300) {
              return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_TOKEN_FAILED",
                                 "Google service account impersonation answered " +
                                     std::to_string(imp_res.value().first.status_code), false);
            }
            const auto imp_doc = nlohmann::json::parse(imp_res.value().second.begin(),
                                                       imp_res.value().second.end(), nullptr, false);
            google_adc_token = imp_doc.is_object() ? jsonStrOr(imp_doc, "accessToken") : std::string{};
            if (imp_doc.is_object()) {
              const std::string expire_time = jsonStrOr(imp_doc, "expireTime");
              if (!expire_time.empty()) parseUtcDateTime(expire_time, adc_expires_at);
            }
          }
          rememberGoogleAccessToken(adc_cache_source, google_adc_token, adc_expires_at);
        }
      }
      }
      // 无 ADC 文件：GCE metadata server 默认服务账号令牌（主机级令牌缓存，语义同 google-auth）。
      std::string gce_metadata_error;
      if (google_adc_token.empty() && !vertex_adc_json.is_object()) {
        const std::string gce_cache_source = "google-gce|" + googleGceMetadataBaseUrl(resolveAuthEnv);
        if (auto cached = lookupGoogleAccessTokenCache(gce_cache_source)) google_adc_token = *cached;
        if (google_adc_token.empty()) {
          int64_t expires_in = 3600;
          auto token_or = googleGceMetadataToken(transport_.get(), stop, resolveAuthEnv, expires_in);
          if (token_or) {
            google_adc_token = std::move(token_or.value());
            rememberGoogleAccessToken(gce_cache_source, google_adc_token, unixNowSeconds() + expires_in);
          } else {
            // 保留 metadata 失败原因，避免非 GCE 机器上只看到笼统的缺少凭据。
            gce_metadata_error = token_or.error().message;
          }
        }
      }
      if (google_adc_token.empty()) {
        return Error::make(ErrorDomain::Credential, "MISSING_CREDENTIAL",
                           "Google Vertex ADC did not yield an access token; configure GOOGLE_APPLICATION_CREDENTIALS or GOOGLE_OAUTH_ACCESS_TOKEN" +
                               (gce_metadata_error.empty() ? std::string{} : " (GCE metadata: " + gce_metadata_error + ")"),
                           false);
      }
    } else if (catalog_provider != nullptr && catalog_provider->auth == CatalogAuth::AwsBedrock) {
      skip_aws_auth = resolveAuthEnv("AWS_BEDROCK_SKIP_AUTH") == "1";
      // 交互式 api-key 登录写入的 bearer token（records.llm-pi-ai/amazon-bedrock）；pi-ai：credential.key 优先。
      if (resolved_secret.empty() && credentials_) {
        auto rec_key = credentials_->readApiKeyRecord("llm-pi-ai/amazon-bedrock");
        if (!rec_key) return rec_key.error();
        if (rec_key.value().has_value() && !rec_key.value()->empty()) {
          resolved_secret = SecretString(*rec_key.value());
          resolved_env_ref.clear();
          used_oauth_grant = false;
        }
      }
      // Bearer token 优先；它不是 AWS 的 access key 引用名。
      if (!profile_.api_key_env.empty() && profile_.api_key_env != "AWS_ACCESS_KEY_ID" &&
          profile_.api_key_env != "AWS_SECRET_ACCESS_KEY" && profile_.api_key_env != "AWS_SESSION_TOKEN") {
        auto ok = tryResolveOneRef(profile_.api_key_env);
        if (!ok) return ok.error();
      }
      if (resolved_secret.empty()) {
        auto ok = tryResolveOneRef("AWS_BEARER_TOKEN_BEDROCK");
        if (!ok) return ok.error();
      }
      if (resolved_secret.empty() && !skip_aws_auth) {
        // 显式 AWS_PROFILE：解析失败必须报错，不得静默回退到 env AK/SK。
        auto applyResolved = [&](const Result<std::optional<AwsTemporaryCredential>>& resolved) -> Result<bool> {
          if (!resolved) return resolved.error();
          if (!resolved.value().has_value()) return false;
          aws_access_key = resolved.value()->access_key;
          aws_secret_key = resolved.value()->secret_key;
          aws_session_token = resolved.value()->session_token;
          used_aws_sigv4 = true;
          return true;
        };
        const std::string explicit_profile = resolveAuthEnv("AWS_PROFILE");
        if (!explicit_profile.empty()) {
          auto resolved = resolveAwsProfileCredential(explicit_profile, loadAwsProfileByName, resolveAuthEnv,
                                                      transport_.get(), stop);
          auto applied = applyResolved(resolved);
          if (!applied) return applied.error();
          if (!applied.value()) {
            return Error::make(ErrorDomain::Credential, "AWS_PROFILE_INVALID",
                               "AWS profile '" + explicit_profile + "' did not resolve credentials", false);
          }
        }
        if (!used_aws_sigv4) {
          const std::string access_ref = profile_.api_key_env == "AWS_ACCESS_KEY_ID" ? profile_.api_key_env : "AWS_ACCESS_KEY_ID";
          auto a = tryResolveRefValue(access_ref, aws_access_key);
          if (!a) return a.error();
          auto s = tryResolveRefValue("AWS_SECRET_ACCESS_KEY", aws_secret_key);
          if (!s) return s.error();
          auto t = tryResolveRefValue("AWS_SESSION_TOKEN", aws_session_token);
          if (!t) return t.error();
          used_aws_sigv4 = a.value() && s.value();
          if (!used_aws_sigv4) {
            aws_access_key.clear();
            aws_secret_key.clear();
            aws_session_token.clear();
            // 无 AWS_PROFILE 时 default profile 是可选的：未配置则继续 ECS/WebIdentity。
            if (loadAwsProfileByName("default").found) {
              auto resolved = resolveAwsProfileCredential("default", loadAwsProfileByName, resolveAuthEnv,
                                                          transport_.get(), stop);
              auto applied = applyResolved(resolved);
              if (!applied) return applied.error();
            }
          }
        }
      }
      // ECS 任务角色：从容器凭据端点取临时 AK/SK/SessionToken。
      if (!used_aws_sigv4 && resolved_secret.empty() && transport_) {
        auto ecs = fetchAwsEcsContainerCredential(*transport_, stop, resolveAuthEnv);
        if (!ecs) return ecs.error();
        if (ecs.value().has_value()) {
          aws_access_key = ecs.value()->access_key;
          aws_secret_key = ecs.value()->secret_key;
          aws_session_token = ecs.value()->session_token;
          used_aws_sigv4 = true;
        }
      }
      // WebIdentity：用 token 文件向 STS 换取临时 AK/SK/SessionToken。
      if (!used_aws_sigv4 && resolved_secret.empty() && transport_) {
        const std::string token_file = resolveAuthEnv("AWS_WEB_IDENTITY_TOKEN_FILE");
        const std::string role_arn = resolveAuthEnv("AWS_ROLE_ARN");
        if (!token_file.empty() && !role_arn.empty()) {
          std::string region = resolveAuthEnv("AWS_REGION");
          if (region.empty()) region = resolveAuthEnv("AWS_DEFAULT_REGION");
          if (region.empty()) region = loadAwsProfile().region;
          if (region.empty()) region = "us-east-1";
          std::string session_name = resolveAuthEnv("AWS_ROLE_SESSION_NAME");
          if (session_name.empty()) session_name = "dsh-session";
          const std::string cache_key = "web-identity|" + region + "|" + role_arn + "|" +
                                      session_name + "|" + token_file;
          if (auto hit = lookupAwsCredentialCache(cache_key)) {
            aws_access_key = hit->access_key;
            aws_secret_key = hit->secret_key;
            aws_session_token = hit->session_token;
            used_aws_sigv4 = true;
          } else {
            const std::string token = trimAsciiCopy(readTextFile(token_file));
            if (!token.empty()) {
            std::string form = "Action=AssumeRoleWithWebIdentity&Version=2011-06-15&RoleArn=" +
                               formUrlEncode(role_arn) + "&RoleSessionName=" + formUrlEncode(session_name) +
                               "&WebIdentityToken=" + formUrlEncode(token);
            net::HttpRequest req;
            req.method = "POST";
            req.url = awsStsEndpoint(region);
            req.headers.emplace_back("Accept", "application/xml");
            req.headers.emplace_back("Content-Type", "application/x-www-form-urlencoded");
            req.body = std::move(form);
            req.connect_timeout_ms = 8'000;
            req.idle_timeout_ms = 12'000;
            req.allow_redirects = false;
            auto res = transport_->sendBuffered(req, stop, 512u * 1024u);
            if (!res) return res.error();
            const int status = res.value().first.status_code;
            if (status < 200 || status >= 300) {
              return Error::make(ErrorDomain::Credential, "WEB_IDENTITY_FAILED",
                                 "STS AssumeRoleWithWebIdentity answered " + std::to_string(status), false);
            }
            const std::string body = res.value().second;
            AwsTemporaryCredential temp;
            temp.access_key = xmlTagText(body, "AccessKeyId");
            temp.secret_key = xmlTagText(body, "SecretAccessKey");
            temp.session_token = xmlTagText(body, "SessionToken");
            parseUtcDateTime(xmlTagText(body, "Expiration"), temp.expires_at);
            if (temp.access_key.empty() || temp.secret_key.empty()) {
              return Error::make(ErrorDomain::Credential, "WEB_IDENTITY_FAILED",
                                 "STS AssumeRoleWithWebIdentity returned no usable credentials", false);
            }
            rememberAwsCredential(cache_key, temp);
            aws_access_key = temp.access_key;
            aws_secret_key = temp.secret_key;
            aws_session_token = temp.session_token;
            used_aws_sigv4 = true;
          }
          }
        }
      }
    } else if (auth_order_ == DeepSeekAuthOrder::PreferAccountThenApiKey) {
      auto acc_ok = tryResolveAccount();
      if (!acc_ok) return acc_ok.error();
      if (!acc_ok.value()) {
        auto key_ok = tryResolveApiKey();
        if (!key_ok) return key_ok.error();
      }
    } else {
      auto key_ok = tryResolveApiKey();
      if (!key_ok) return key_ok.error();
      if (!key_ok.value() && auth_order_ == DeepSeekAuthOrder::PreferApiKeyThenAccount) {
        auto acc_ok = tryResolveAccount();
        if (!acc_ok) return acc_ok.error();
      }
    }

    // 仅非目录的自定义端点且未命名任何凭据时允许无密钥直连（如本地 Ollama/vLLM）；目录 provider 必须真实解析到凭据。
    const bool allow_keyless_custom =
        catalog_provider == nullptr &&
        profile_.provider_id != "deepseek-official" &&
        profile_.provider_id != "deepseek-account" &&
        !is_gemini_proto &&
        profile_.api_key_env.empty() &&
        !profile_.base_url.empty();

    if (resolved_secret.empty() && !used_aws_sigv4 && !used_google_adc && !skip_aws_auth && !allow_keyless_custom) {
      if (catalog_provider != nullptr && catalog_provider->credential_envs.empty()) {
        return Error::make(ErrorDomain::Credential, "MISSING_CREDENTIAL",
                           "Provider '" + profile_.provider_id +
                               "' authenticates through OAuth sign-in, which this build does not implement yet");
      }
      std::string fallback_list;
      if (catalog_provider != nullptr) {
        for (const auto& ref : catalog_provider->credential_envs) {
          if (!fallback_list.empty()) fallback_list += ", ";
          fallback_list += ref;
        }
      }
      const std::string hint =
          allow_account_here
              ? "Sign in with DeepSeek account or configure '" + profile_.api_key_env + "'"
              : "No API key configured for credential ref '" + profile_.api_key_env + "'" +
                    (fallback_list.empty() ? std::string{} : " (env fallbacks: " + fallback_list + ")");
      return Error::make(ErrorDomain::Credential, "MISSING_CREDENTIAL", hint);
    }

    // rc.4：不在内置目录里的路由必须显式声明 api；兼容层缺省填充的 openai-completions（api_explicit=false）不是真实的显式声明。
    // DeepSeek 官方/账号路由是 DSH-N 代码固定 protocol 的程序化路由，不受此约束；放在凭据解析之后以保留既有鉴权错误优先级。
    if (catalog_provider == nullptr && !profile_.api_explicit && !is_deepseek_messages &&
        profile_.provider_id != "deepseek-official" && profile_.provider_id != "deepseek-account") {
      return Error::make(ErrorDomain::Llm, "MISSING_PROTOCOL",
                         "Provider '" + profile_.provider_id +
                             "' is not a built-in catalog route and does not declare an explicit api protocol",
                         false);
    }
    if (is_codex_proto && !resolved_secret.empty()) {
      // Codex OAuth 访问令牌是 JWT，chatgpt_account_id 取自固定 claim；也允许用环境变量覆盖非 JWT 令牌。
      const std::string token(resolved_secret.expose());
      const size_t d1 = token.find('.');
      const size_t d2 = d1 == std::string::npos ? std::string::npos : token.find('.', d1 + 1);
      if (d1 != std::string::npos && d2 != std::string::npos) {
        std::string payload = token.substr(d1 + 1, d2 - d1 - 1);
        for (char& c : payload) {
          if (c == '-') c = '+';
          else if (c == '_') c = '/';
        }
        while (payload.size() % 4 != 0) payload.push_back('=');
        if (auto decoded = crypto::fromBase64(payload); decoded.has_value()) {
          const auto claims = nlohmann::json::parse(decoded->begin(), decoded->end(), nullptr, false);
          if (claims.is_object() && claims.contains("https://api.openai.com/auth") &&
              claims["https://api.openai.com/auth"].is_object()) {
            codex_account_id = jsonStrOr(claims["https://api.openai.com/auth"], "chatgpt_account_id");
          }
        }
      }
      if (codex_account_id.empty()) codex_account_id = resolveAuthEnv("OPENAI_CODEX_ACCOUNT_ID");
      if (codex_account_id.empty()) {
        return Error::make(ErrorDomain::Credential, "MISSING_CREDENTIAL",
                           "Provider 'openai-codex' could not read chatgpt_account_id from OPENAI_CODEX_ACCESS_TOKEN; "
                           "set OPENAI_CODEX_ACCOUNT_ID when using a non-JWT access token", false);
      }
    }
    if (!resolved_secret.empty()) {
      if (used_account_token) {
        auth_headers.emplace_back(std::string(account::kAccountTokenHeader),
                                  std::string(resolved_secret.expose()));
        // 使用 DSH 账号令牌发出的请求统一携带客户端平台与版本标识头
        for (auto& kv : account::clientIdentityHeaders(true)) {
          auth_headers.push_back(std::move(kv));
        }
      } else {
        const std::string secret(resolved_secret.expose());
        const CatalogAuth auth_kind = catalog_provider != nullptr ? catalog_provider->auth : CatalogAuth::ByProtocol;
        if (profile_.provider_id == "github-copilot") {
          // pi-ai anthropic-messages.js：github-copilot 固定 Bearer（Copilot token），无论协议都不发 x-api-key
          auth_headers.emplace_back("Authorization", "Bearer " + secret);
        } else if (auth_kind == CatalogAuth::CloudflareGateway) {
          // Cloudflare AI Gateway：凭据走 cf-aig-authorization，上游/下游认证头被显式清空
          auth_headers.emplace_back("cf-aig-authorization", "Bearer " + secret);
        } else if (auth_kind == CatalogAuth::Azure) {
          if (is_azure_responses) auth_headers.emplace_back("api-key", secret);
          else auth_headers.emplace_back("Authorization", "Bearer " + secret);
        } else if (auth_kind == CatalogAuth::AnthropicTokenAware) {
          // pi-ai anthropic resolver：ANTHROPIC_AUTH_TOKEN 与 ANTHROPIC_OAUTH_TOKEN 是 Bearer 令牌；ANTHROPIC_API_KEY 才走 x-api-key。
          // OAuth 登录得到的令牌（sk-ant-oat…）同样是 Bearer，并带 Claude Code 身份头与 oauth beta。
          const bool anthropic_oauth = used_oauth_grant || secret.find("sk-ant-oat") != std::string::npos;
          if (resolved_env_ref == "ANTHROPIC_AUTH_TOKEN" || resolved_env_ref == "ANTHROPIC_OAUTH_TOKEN" ||
              anthropic_oauth) {
            auth_headers.emplace_back("Authorization", "Bearer " + secret);
            if (anthropic_oauth) {
              auth_headers.emplace_back("x-app", "cli");
              anthropic_oauth_beta = true;
            }
          } else {
            auth_headers.emplace_back("x-api-key", secret);
          }
        } else if (wire_protocol == "anthropic-messages" &&
                   (used_oauth_grant || secret.find("sk-ant-oat") != std::string::npos)) {
          // 任意 anthropic-messages 路由（含自定义路由）的 OAuth 令牌：对齐 pi-ai createClient → Bearer + Claude Code 身份头
          auth_headers.emplace_back("Authorization", "Bearer " + secret);
          auth_headers.emplace_back("x-app", "cli");
          anthropic_oauth_beta = true;
        } else if (wire_protocol == "anthropic-messages" || wire_protocol == "deepseek-messages") {
          // 对齐原版 llm-deepseek-api-key：DeepSeek Messages API Key 模式与 Anthropic 统一走 x-api-key，保证 files-v3.json scope 跨端共享
          auth_headers.emplace_back("x-api-key", secret);
        } else if (is_gemini_proto || auth_kind == CatalogAuth::GoogleCloud) {
          auth_headers.emplace_back("x-goog-api-key", secret);
        } else {
          auth_headers.emplace_back("Authorization", "Bearer " + secret);
        }
      }
    } else if (used_google_adc && !google_adc_token.empty()) {
      auth_headers.emplace_back("Authorization", "Bearer " + google_adc_token);
    }

  return Result<void>::success();
}

}  // namespace dsh::llm::detail
