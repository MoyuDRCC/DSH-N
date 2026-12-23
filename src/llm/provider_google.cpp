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

namespace dsh::llm::detail {

// ---- Google ADC 的最小实现：服务账号 RS256 JWT、authorized_user 刷新令牌、external_account。 ----

struct GoogleAccessTokenCacheEntry {
  std::string access_token;
  int64_t expires_at = 0;
};

std::mutex gGoogleAccessTokenCacheMutex;
std::map<std::string, GoogleAccessTokenCacheEntry> gGoogleAccessTokenCache;

std::optional<std::string> lookupGoogleAccessTokenCache(const std::string& source) {
  const int64_t now = unixNowSeconds();
  std::scoped_lock lock(gGoogleAccessTokenCacheMutex);
  const auto it = gGoogleAccessTokenCache.find(source);
  if (it == gGoogleAccessTokenCache.end()) return std::nullopt;
  if (it->second.expires_at > now + kTokenRefreshSkewSeconds) return it->second.access_token;
  gGoogleAccessTokenCache.erase(it);
  return std::nullopt;
}

void rememberGoogleAccessToken(const std::string& source, std::string token, int64_t expires_at) {
  if (token.empty() || expires_at <= unixNowSeconds() + kTokenRefreshSkewSeconds) return;
  std::scoped_lock lock(gGoogleAccessTokenCacheMutex);
  gGoogleAccessTokenCache[source] = {std::move(token), expires_at};
}


// external_account + environment_id(aws)：按 google-auth-library 顺序解析 region/凭据（env → IMDS/IMDSv2），
// 再签名 STS GetCallerIdentity 并生成 Google STS 要求的 URL 编码 subject token JSON。
Result<std::string> awsExternalAccountSubjectToken(
    net::IHttpTransport* transport, std::stop_token stop, const nlohmann::json& source,
    const std::string& audience, const std::function<std::string(std::string_view)>& resolve_auth_env) {
  std::string imds_token;
  bool imds_token_loaded = false;
  auto metadataToken = [&]() -> Result<std::string> {
    if (imds_token_loaded) return imds_token;
    imds_token_loaded = true;
    const std::string token_url = jsonStrOr(source, "imdsv2_session_token_url");
    if (token_url.empty()) return imds_token;
    if (transport == nullptr) {
      return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                         "Google external_account IMDSv2 requires an HTTP transport", false);
    }
    net::HttpRequest req;
    req.method = "PUT";
    req.url = token_url;
    req.headers.emplace_back("x-aws-ec2-metadata-token-ttl-seconds", "300");
    req.connect_timeout_ms = 2'000;
    req.idle_timeout_ms = 4'000;
    req.allow_redirects = false;
    auto res = transport->sendBuffered(req, stop, 64u * 1024u);
    if (!res) return res.error();
    if (res.value().first.status_code < 200 || res.value().first.status_code >= 300) {
      return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                         "AWS IMDSv2 token endpoint answered " +
                             std::to_string(res.value().first.status_code), false);
    }
    imds_token = trimAsciiCopy(res.value().second);
    return imds_token;
  };
  auto metadataGet = [&](const std::string& url) -> Result<std::string> {
    if (transport == nullptr) {
      return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                         "Google external_account AWS metadata requires an HTTP transport", false);
    }
    auto token = metadataToken();
    if (!token) return token.error();
    net::HttpRequest req;
    req.method = "GET";
    req.url = url;
    if (!token.value().empty()) req.headers.emplace_back("x-aws-ec2-metadata-token", token.value());
    req.connect_timeout_ms = 2'000;
    req.idle_timeout_ms = 4'000;
    req.allow_redirects = false;
    auto res = transport->sendBuffered(req, stop, 128u * 1024u);
    if (!res) return res.error();
    if (res.value().first.status_code < 200 || res.value().first.status_code >= 300) {
      return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                         "AWS metadata endpoint answered " +
                             std::to_string(res.value().first.status_code), false);
    }
    return res.value().second;
  };
  std::string region = resolve_auth_env("AWS_REGION");
  if (region.empty()) region = resolve_auth_env("AWS_DEFAULT_REGION");
  if (region.empty()) {
    const std::string region_url = jsonStrOr(source, "region_url");
    if (!region_url.empty()) {
      auto body = metadataGet(region_url);
      if (!body) return body.error();
      const std::string az = trimAsciiCopy(body.value());
      // IMDS availability-zone 末位是可用区字母，去掉后得到 region。
      if (!az.empty()) region = az.size() > 1 ? az.substr(0, az.size() - 1) : az;
    }
  }
  if (region.empty()) {
    return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                       "Google external_account AWS region is unavailable", false);
  }
  std::string verification_url = jsonStrOr(source, "regional_cred_verification_url");
  for (size_t pos = 0; (pos = verification_url.find("{region}", pos)) != std::string::npos;
       pos += region.size()) {
    verification_url.replace(pos, 8, region);
  }
  if (verification_url.empty()) {
    std::string endpoint = awsStsEndpoint(region);
    while (!endpoint.empty() && endpoint.back() == '/') endpoint.pop_back();
    verification_url = endpoint + "?Action=GetCallerIdentity&Version=2011-06-15";
  }
  std::string access_key = resolve_auth_env("AWS_ACCESS_KEY_ID");
  std::string secret_key = resolve_auth_env("AWS_SECRET_ACCESS_KEY");
  std::string session_token = resolve_auth_env("AWS_SESSION_TOKEN");
  if (access_key.empty() || secret_key.empty()) {
    const std::string credentials_url = jsonStrOr(source, "url");
    if (credentials_url.empty()) {
      return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                         "Google external_account AWS environment credentials are missing", false);
    }
    auto role = metadataGet(credentials_url);
    if (!role) return role.error();
    const std::string role_name = trimAsciiCopy(role.value());
    if (role_name.empty()) {
      return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                         "AWS metadata instance role name is empty", false);
    }
    std::string credentials_role_url = credentials_url;
    if (!credentials_role_url.empty() && credentials_role_url.back() == '/') credentials_role_url.pop_back();
    credentials_role_url += "/" + role_name;
    auto credentials = metadataGet(credentials_role_url);
    if (!credentials) return credentials.error();
    AwsTemporaryCredential temp;
    if (!parseAwsTemporaryCredential(credentials.value(), temp)) {
      return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                         "AWS metadata credentials endpoint returned no usable credentials", false);
    }
    access_key = temp.access_key;
    secret_key = temp.secret_key;
    session_token = temp.session_token;
  }
  net::HttpRequest verify_req;
  verify_req.method = "POST";
  verify_req.url = verification_url;
  verify_req.headers.emplace_back("x-goog-cloud-target-resource", audience);
  signAwsRequest(verify_req, access_key, secret_key, session_token, region, "sts", false);
  nlohmann::json headers = nlohmann::json::array();
  for (const auto& [name, value] : verify_req.headers) {
    std::string key = name;
    for (char& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    headers.push_back(nlohmann::json{{"key", key}, {"value", value}});
  }
  const nlohmann::json token_doc = {
      {"url", verification_url}, {"method", "POST"}, {"headers", headers}};
  return formUrlEncode(token_doc.dump());
}

// 对齐 google-auth-library getServiceAccountEmail：从 impersonation URL 的
// .../serviceAccounts/<email>:generateAccessToken 中取目标服务账号邮箱。
std::string googleImpersonatedServiceAccountEmail(const nlohmann::json& config) {
  const std::string url = jsonStrOr(config, "service_account_impersonation_url");
  const std::string marker = "serviceAccounts/";
  const std::string suffix = ":generateAccessToken";
  const size_t marker_pos = url.rfind(marker);
  if (marker_pos == std::string::npos || url.size() < marker_pos + marker.size() + suffix.size()) return {};
  if (url.compare(url.size() - suffix.size(), suffix.size(), suffix) != 0) return {};
  const size_t email_begin = marker_pos + marker.size();
  const size_t email_end = url.size() - suffix.size();
  if (email_end <= email_begin) return {};
  const std::string email = url.substr(email_begin, email_end - email_begin);
  return email.find(':') == std::string::npos ? email : std::string{};
}

// external_account credential_source.executable：执行命令并解析 google-auth-library 的 v1 JSON 响应。
Result<std::string> googleExternalAccountExecutableSubject(const nlohmann::json& config,
                                                           const nlohmann::json& executable,
                                                           const std::string& audience,
                                                           const std::string& subject_type,
                                                           bool allow_executables) {
  // google-auth-library 默认禁止 executable 凭据源：必须显式 GOOGLE_EXTERNAL_ACCOUNT_ALLOW_EXECUTABLES=1。
  if (!allow_executables) {
    return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                       "Google external_account executable credential source requires GOOGLE_EXTERNAL_ACCOUNT_ALLOW_EXECUTABLES=1",
                       false);
  }
  const std::string command = jsonStrOr(executable, "command");
  if (command.empty()) {
    return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                       "Google external_account credential_source.executable requires command", false);
  }
  std::vector<std::pair<std::string, std::string>> env = {
      {"GOOGLE_EXTERNAL_ACCOUNT_AUDIENCE", audience},
      {"GOOGLE_EXTERNAL_ACCOUNT_TOKEN_TYPE", subject_type},
      {"GOOGLE_EXTERNAL_ACCOUNT_INTERACTIVE", "0"}};
  const std::string output_file = jsonStrOr(executable, "output_file");
  if (!output_file.empty()) env.emplace_back("GOOGLE_EXTERNAL_ACCOUNT_OUTPUT_FILE", output_file);
  const std::string impersonated_email = googleImpersonatedServiceAccountEmail(config);
  if (!impersonated_email.empty()) {
    env.emplace_back("GOOGLE_EXTERNAL_ACCOUNT_IMPERSONATED_EMAIL", impersonated_email);
  }
  // google-auth-library 的 executable v1 响应校验（stdout 与 output_file 缓存共用）。
  auto subjectFromDoc = [&](const nlohmann::json& doc) -> Result<std::string> {
    // 兼容 ADC 的 format.subject_token_field_name（若显式配置）。
    if (config.contains("format") && config["format"].is_object() &&
        jsonStrOr(config["format"], "type") == "json") {
      const std::string field = jsonStrOr(config["format"], "subject_token_field_name");
      if (!field.empty()) {
        const std::string subject = jsonStrOr(doc, field.c_str());
        if (!subject.empty()) return subject;
      }
    }
    if (doc.contains("success") && doc["success"].is_boolean()) {
      if (auto version = doc.find("version"); version != doc.end() && version->is_number()) {
        if (version->get<int>() != 1) {
          return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                             "Google external_account executable version is not supported", false);
        }
      }
      if (!doc["success"].get<bool>()) {
        const std::string code = jsonStrOr(doc, "code");
        const std::string message = jsonStrOr(doc, "message");
        return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                           "Google external_account executable reported failure" +
                               (code.empty() ? std::string{} : " (" + code + ")") +
                               (message.empty() ? std::string{} : ": " + message),
                           false);
      }
      if (auto exp = doc.find("expiration_time"); exp != doc.end() && exp->is_number()) {
        const int64_t expires_at = static_cast<int64_t>(exp->get<double>());
        if (expires_at > 0 && expires_at <= unixNowSeconds()) {
          return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                             "Google external_account executable response is expired", false);
        }
      }
      const std::string token_type = jsonStrOr(doc, "token_type");
      const std::string subject = token_type.find("saml2") != std::string::npos
                                      ? jsonStrOr(doc, "saml_response")
                                      : jsonStrOr(doc, "id_token");
      if (!subject.empty()) return subject;
    }
    const std::string subject = jsonStrOr(doc, "subject_token");
    if (!subject.empty()) return subject;
    return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                       "Google external_account executable returned no subject token", false);
  };

  // timeout_millis：google-auth-library 默认 30 秒，允许 5 秒~2 分钟；先校验，避免合法缓存掩盖非法配置。
  int64_t timeout_ms = 30'000;
  if (auto it = executable.find("timeout_millis"); it != executable.end() && it->is_number()) {
    timeout_ms = static_cast<int64_t>(it->get<double>());
  }
  if (timeout_ms < 5'000 || timeout_ms > 120'000) {
    return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                       "Google external_account executable timeout must be between 5000 and 120000 milliseconds",
                       false);
  }

  // output_file：库先读该文件；只有带未过期 expiration_time 的有效响应才复用（不再执行命令）。
  if (!output_file.empty()) {
    const std::string cached = readTextFile(output_file);
    if (!cached.empty()) {
      const auto cached_doc = nlohmann::json::parse(cached.begin(), cached.end(), nullptr, false);
      if (cached_doc.is_object()) {
        bool fresh = false;
        if (auto exp = cached_doc.find("expiration_time"); exp != cached_doc.end() && exp->is_number()) {
          fresh = static_cast<int64_t>(exp->get<double>()) > unixNowSeconds();
        }
        // 只有标准 v1 成功响应才可复用（success=true）；缺 success 的 subject_token 文档不当作缓存。
        const bool succeeded = cached_doc.contains("success") && cached_doc["success"].is_boolean() &&
                               cached_doc["success"].get<bool>();
        if (fresh && succeeded) {
          auto cached_subject = subjectFromDoc(cached_doc);
          if (cached_subject) return cached_subject;
        }
      }
    }
  }
  std::string output;
  bool timed_out = false;
  if (!runShellCommandWithEnv(command, env, output, timeout_ms, &timed_out)) {
    if (timed_out) {
      return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                         "Google external_account executable timed out after " +
                             std::to_string(timeout_ms) + " milliseconds",
                         false);
    }
    return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                       "Google external_account executable failed or was not executable", false);
  }
  const auto doc = nlohmann::json::parse(output.begin(), output.end(), nullptr, false);
  if (!doc.is_object()) {
    return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                       "Google external_account executable did not return JSON", false);
  }
  // output_file 模式下响应必须带 expiration_time（上游同语义），否则缓存无法判断过期。
  if (!output_file.empty() && (!doc.contains("expiration_time") || !doc["expiration_time"].is_number())) {
    return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_INVALID",
                       "Google external_account executable response must include expiration_time when output_file is set",
                       false);
  }
  return subjectFromDoc(doc);
}

// GCE metadata server（google-auth ADC 的最后一档）：默认服务账号访问令牌与项目 ID。
// getBaseUrl 语义同 gcp-metadata：GCE_METADATA_IP → GCE_METADATA_HOST → 169.254.169.254；无 scheme 时补 http://。
std::string googleGceMetadataBaseUrl(const std::function<std::string(std::string_view)>& resolve_auth_env) {
  std::string host = resolve_auth_env("GCE_METADATA_IP");
  if (host.empty()) host = resolve_auth_env("GCE_METADATA_HOST");
  if (host.empty()) host = "169.254.169.254";
  if (host.find("://") == std::string::npos) host = "http://" + host;
  while (!host.empty() && host.back() == '/') host.pop_back();
  return host;
}

// 一次 metadata GET；未用 env 覆盖主机且主地址连接失败时，再试 metadata.google.internal（gcp-metadata fastFail 双路的近似）。
Result<std::pair<int, std::string>> googleGceMetadataGet(
    net::IHttpTransport* transport, std::stop_token stop,
    const std::function<std::string(std::string_view)>& resolve_auth_env, const std::string& path,
    size_t max_bytes) {
  net::HttpRequest req;
  req.method = "GET";
  req.url = googleGceMetadataBaseUrl(resolve_auth_env) + path;
  req.headers.emplace_back("Metadata-Flavor", "Google");
  req.headers.emplace_back("Accept", "application/json");
  req.connect_timeout_ms = 8'000;
  req.idle_timeout_ms = 12'000;
  req.allow_redirects = false;
  auto res = transport->sendBuffered(req, stop, max_bytes);
  if (!res && resolve_auth_env("GCE_METADATA_IP").empty() && resolve_auth_env("GCE_METADATA_HOST").empty()) {
    req.url = "http://metadata.google.internal" + path;
    res = transport->sendBuffered(req, stop, max_bytes);
  }
  if (!res) return res.error();
  return std::make_pair(res.value().first.status_code, res.value().second);
}

Result<std::string> googleGceMetadataToken(net::IHttpTransport* transport, std::stop_token stop,
                                           const std::function<std::string(std::string_view)>& resolve_auth_env,
                                           int64_t& expires_in) {
  if (transport == nullptr) {
    return Error::make(ErrorDomain::Credential, "MISSING_CREDENTIAL",
                       "Google GCE metadata requires an HTTP transport", false);
  }
  auto meta = googleGceMetadataGet(transport, stop, resolve_auth_env,
                                   "/computeMetadata/v1/instance/service-accounts/default/token",
                                   64u * 1024u);
  if (!meta) return meta.error();
  if (meta.value().first < 200 || meta.value().first >= 300) {
    return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_TOKEN_FAILED",
                       "Google GCE metadata server answered " + std::to_string(meta.value().first), false);
  }
  const auto doc = nlohmann::json::parse(meta.value().second.begin(), meta.value().second.end(), nullptr, false);
  if (!doc.is_object()) {
    return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_TOKEN_FAILED",
                       "Google GCE metadata server did not return JSON", false);
  }
  const std::string token = jsonStrOr(doc, "access_token");
  if (token.empty()) {
    return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_TOKEN_FAILED",
                       "Google GCE metadata server returned no access_token", false);
  }
  expires_in = 3600;
  if (auto it = doc.find("expires_in"); it != doc.end() && it->is_number()) {
    expires_in = static_cast<int64_t>(it->get<double>());
  }
  return token;
}

Result<std::string> googleGceMetadataProjectId(net::IHttpTransport* transport, std::stop_token stop,
                                               const std::function<std::string(std::string_view)>& resolve_auth_env) {
  if (transport == nullptr) {
    return Error::make(ErrorDomain::Credential, "MISSING_CREDENTIAL",
                       "Google GCE metadata requires an HTTP transport", false);
  }
  auto meta = googleGceMetadataGet(transport, stop, resolve_auth_env,
                                   "/computeMetadata/v1/project/project-id", 16u * 1024u);
  if (!meta) return meta.error();
  if (meta.value().first < 200 || meta.value().first >= 300) {
    return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_TOKEN_FAILED",
                       "Google GCE metadata server answered " + std::to_string(meta.value().first), false);
  }
  const std::string project = trimAsciiCopy(meta.value().second);
  if (project.empty()) {
    return Error::make(ErrorDomain::Credential, "GOOGLE_ADC_TOKEN_FAILED",
                       "Google GCE metadata server returned no project id", false);
  }
  return project;
}

}  // namespace dsh::llm::detail
