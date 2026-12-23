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

// 读取 ~/.aws/sso/cache（或基于 sso_session/sso_start_url 的 SSO token 缓存）。
struct AwsSsoCacheToken {
  std::string access_token;
  std::string refresh_token;
  std::string client_id;
  std::string client_secret;
  std::string start_url;
  int64_t expires_at = 0;
  std::string cache_file;
};

// 刷新后的 SSO token 保存在进程内，避免同一过期缓存反复触发 OIDC 刷新。
struct AwsSsoRefreshedToken {
  std::string access_token;
  std::string refresh_token;
  int64_t expires_at = 0;
};
std::mutex gAwsSsoRefreshMutex;
std::map<std::string, AwsSsoRefreshedToken> gAwsSsoRefreshedTokens;

std::string formatAwsDateTimeUtc(int64_t seconds) {
  const std::time_t value = static_cast<std::time_t>(seconds);
  std::tm tm{};
#ifdef _WIN32
  gmtime_s(&tm, &value);
#else
  gmtime_r(&value, &tm);
#endif
  char buffer[32]{};
  std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &tm);
  return buffer;
}

bool parseAwsSsoCacheToken(std::string_view raw, AwsSsoCacheToken& out) {
  const auto doc = nlohmann::json::parse(raw.begin(), raw.end(), nullptr, false);
  if (!doc.is_object()) return false;
  out.access_token = jsonStrOr(doc, "accessToken");
  out.refresh_token = jsonStrOr(doc, "refreshToken");
  out.client_id = jsonStrOr(doc, "clientId");
  out.client_secret = jsonStrOr(doc, "clientSecret");
  out.start_url = jsonStrOr(doc, "startUrl");
  if (auto it = doc.find("expiresAt"); it != doc.end()) {
    if (it->is_string()) {
      parseUtcDateTime(it->get<std::string>(), out.expires_at);
    } else if (it->is_number()) {
      const double value = it->get<double>();
      out.expires_at = static_cast<int64_t>(value > 1e11 ? value / 1000.0 : value);
    }
  }
  return !out.access_token.empty();
}

Result<AwsSsoCacheToken> loadAwsSsoCacheToken(
    const AwsSharedProfile& shared,
    const std::function<std::string(std::string_view)>& resolve_auth_env) {
  std::string home = resolve_auth_env("USERPROFILE");
  if (home.empty()) home = resolve_auth_env("HOME");
  if (home.empty()) {
    return Error::make(ErrorDomain::Credential, "AWS_SSO_FAILED",
                       "AWS SSO cache directory is unavailable: HOME is not set", false);
  }
  const std::filesystem::path dir = std::filesystem::path(home) / ".aws" / "sso" / "cache";
  // sso_session 缓存按 session 名 SHA1 命名，旧式 sso_* profile 按 sso_start_url 的 SHA1 命名。
  const std::string hash_input = shared.sso_session.empty() ? shared.sso_start_url : shared.sso_session;
  const std::filesystem::path preferred =
      hash_input.empty() ? std::filesystem::path{} : dir / (crypto::sha1Hex(hash_input) + ".json");
  std::error_code ec;
  if (!preferred.empty() && std::filesystem::is_regular_file(preferred, ec)) {
    AwsSsoCacheToken token;
    if (parseAwsSsoCacheToken(readTextFile(preferred), token)) {
      token.cache_file = preferred.string();
      return token;
    }
  }
  // 文件名算法可能随 CLI 版本不同，兜底扫描 cache 目录并按 startUrl 匹配。
  for (auto it = std::filesystem::directory_iterator(dir, ec);
       !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
    if (!it->is_regular_file(ec) || it->path().extension() != ".json") continue;
    if (!preferred.empty() && it->path() == preferred) continue;
    AwsSsoCacheToken token;
    if (!parseAwsSsoCacheToken(readTextFile(it->path()), token)) continue;
    if (!shared.sso_start_url.empty() && token.start_url != shared.sso_start_url) continue;
    token.cache_file = it->path().string();
    return token;
  }
  return Error::make(ErrorDomain::Credential, "AWS_SSO_FAILED",
                     "AWS SSO token cache was not found; run 'aws sso login' for this profile", false);
}

// 用缓存的 refreshToken 走 SSO OIDC CreateToken 换新 access token，并生成更新后的完整 token。
Result<AwsSsoCacheToken> refreshAwsSsoAccessToken(const AwsSsoCacheToken& token, std::string_view region,
                                                   net::IHttpTransport& transport, std::stop_token stop) {
  if (token.refresh_token.empty() || token.client_id.empty() || token.client_secret.empty()) {
    return Error::make(ErrorDomain::Credential, "AWS_SSO_FAILED",
                       "AWS SSO session token has expired and has no refreshToken; run 'aws sso login'", false);
  }
  net::HttpRequest req;
  req.method = "POST";
  req.url = "https://oidc." + std::string(region) + "." + awsServiceDomain(region) + "/token";
  req.headers.emplace_back("Accept", "application/json");
  req.headers.emplace_back("Content-Type", "application/json");
  req.body = nlohmann::json{{"clientId", token.client_id},
                            {"clientSecret", token.client_secret},
                            {"refreshToken", token.refresh_token},
                            {"grantType", "refresh_token"}}
                 .dump();
  req.connect_timeout_ms = 8'000;
  req.idle_timeout_ms = 12'000;
  req.allow_redirects = false;
  auto res = transport.sendBuffered(req, stop, 128u * 1024u);
  if (!res) return res.error();
  if (res.value().first.status_code < 200 || res.value().first.status_code >= 300) {
    return Error::make(ErrorDomain::Credential, "AWS_SSO_FAILED",
                       "AWS SSO OIDC token refresh answered " +
                           std::to_string(res.value().first.status_code), false);
  }
  const auto doc = nlohmann::json::parse(res.value().second.begin(), res.value().second.end(),
                                         nullptr, false);
  const std::string access_token = doc.is_object() ? jsonStrOr(doc, "accessToken") : std::string{};
  if (access_token.empty()) {
    return Error::make(ErrorDomain::Credential, "AWS_SSO_FAILED",
                       "AWS SSO OIDC token refresh returned no accessToken", false);
  }
  int64_t expires_in = 0;
  if (auto it = doc.find("expiresIn"); it != doc.end() && it->is_number()) {
    expires_in = static_cast<int64_t>(it->get<double>());
  }
  if (expires_in <= 0) {
    return Error::make(ErrorDomain::Credential, "AWS_SSO_FAILED",
                       "AWS SSO OIDC token refresh returned no expiresIn", false);
  }
  AwsSsoCacheToken updated = token;
  updated.access_token = access_token;
  const std::string new_refresh_token = jsonStrOr(doc, "refreshToken");
  if (!new_refresh_token.empty()) updated.refresh_token = new_refresh_token;
  updated.expires_at = unixNowSeconds() + expires_in;
  return updated;
}

// 回写 ~/.aws/sso/cache 对应 JSON，保留其余字段（startUrl/region/clientId/clientSecret 等）。
void persistAwsSsoRefreshedToken(const AwsSsoCacheToken& token) {
  if (token.cache_file.empty()) return;
  const auto doc = nlohmann::json::parse(readTextFile(token.cache_file), nullptr, false);
  if (doc.is_discarded() || !doc.is_object()) return;
  nlohmann::json updated = doc;
  updated["accessToken"] = token.access_token;
  updated["expiresAt"] = formatAwsDateTimeUtc(token.expires_at);
  if (!token.refresh_token.empty()) updated["refreshToken"] = token.refresh_token;
  std::ofstream out(token.cache_file, std::ios::binary | std::ios::trunc);
  if (out.is_open()) out << updated.dump(2);
}

Result<std::string> resolveAwsSsoAccessToken(
    const AwsSharedProfile& shared, net::IHttpTransport& transport, std::stop_token stop,
    const std::function<std::string(std::string_view)>& resolve_auth_env) {
  auto token_res = loadAwsSsoCacheToken(shared, resolve_auth_env);
  if (!token_res) return token_res.error();
  AwsSsoCacheToken token = token_res.value();
  const int64_t now = unixNowSeconds();
  {
    std::scoped_lock lock(gAwsSsoRefreshMutex);
    if (auto it = gAwsSsoRefreshedTokens.find(token.cache_file);
        it != gAwsSsoRefreshedTokens.end() && it->second.expires_at > token.expires_at) {
      token.access_token = it->second.access_token;
      token.refresh_token = it->second.refresh_token;
      token.expires_at = it->second.expires_at;
    }
  }
  if (token.expires_at > now + kTokenRefreshSkewSeconds) return token.access_token;
  auto refreshed = refreshAwsSsoAccessToken(token, shared.sso_region, transport, stop);
  if (refreshed) {
    const AwsSsoCacheToken& updated = refreshed.value();
    {
      std::scoped_lock lock(gAwsSsoRefreshMutex);
      gAwsSsoRefreshedTokens[updated.cache_file] = {updated.access_token, updated.refresh_token,
                                                    updated.expires_at};
      persistAwsSsoRefreshedToken(updated);
    }
    return updated.access_token;
  }
  // 镜像 AWS SDK：刷新失败但旧 token 尚未过期时仍可使用。
  if (token.expires_at > now) return token.access_token;
  return refreshed.error();
}

// 调 SSO Portal API：ListAccountRoles 找到目标角色，再 GetRoleCredentials 取临时凭据。
Result<AwsTemporaryCredential> fetchAwsSsoCredential(
    net::IHttpTransport& transport, std::stop_token stop, const AwsSharedProfile& shared,
    const std::function<std::string(std::string_view)>& resolve_auth_env) {
  if (shared.sso_conflict) {
    return Error::make(ErrorDomain::Credential, "AWS_PROFILE_INVALID",
                       "AWS profile has conflicting sso_start_url or sso_region between profile and sso-session",
                       false);
  }
  if (!shared.sso_session.empty() && !shared.sso_session_found) {
    return Error::make(ErrorDomain::Credential, "AWS_PROFILE_INVALID",
                       "AWS sso-session '" + shared.sso_session + "' was not found", false);
  }
  if (shared.sso_start_url.empty() || shared.sso_region.empty() || shared.sso_account_id.empty() ||
      shared.sso_role_name.empty()) {
    return Error::make(ErrorDomain::Credential, "AWS_PROFILE_INVALID",
                       "AWS SSO profile requires sso_start_url, sso_region, sso_account_id and sso_role_name",
                       false);
  }
  auto access_token = resolveAwsSsoAccessToken(shared, transport, stop, resolve_auth_env);
  if (!access_token) return access_token.error();
  const std::string base = "https://portal.sso." + shared.sso_region + "." +
                           awsServiceDomain(shared.sso_region);
  auto ssoGet = [&](const std::string& url) -> Result<nlohmann::json> {
    net::HttpRequest req;
    req.method = "GET";
    req.url = url;
    req.headers.emplace_back("Accept", "application/json");
    req.headers.emplace_back("x-amz-sso_bearer_token", access_token.value());
    req.connect_timeout_ms = 8'000;
    req.idle_timeout_ms = 12'000;
    req.allow_redirects = false;
    auto res = transport.sendBuffered(req, stop, 512u * 1024u);
    if (!res) return res.error();
    if (res.value().first.status_code < 200 || res.value().first.status_code >= 300) {
      return Error::make(ErrorDomain::Credential, "AWS_SSO_FAILED",
                         "AWS SSO endpoint answered " +
                             std::to_string(res.value().first.status_code), false);
    }
    auto doc = nlohmann::json::parse(res.value().second.begin(), res.value().second.end(),
                                     nullptr, false);
    if (!doc.is_object()) {
      return Error::make(ErrorDomain::Credential, "AWS_SSO_FAILED",
                         "AWS SSO endpoint did not return JSON", false);
    }
    return doc;
  };
  std::string next_token;
  for (int page = 0; page < 32; ++page) {
    std::string url = base + "/assignment/roles?account_id=" + formUrlEncode(shared.sso_account_id);
    if (!next_token.empty()) url += "&next_token=" + formUrlEncode(next_token);
    auto roles = ssoGet(url);
    if (!roles) return roles.error();
    if (auto it = roles.value().find("roleList"); it != roles.value().end() && it->is_array()) {
      for (const auto& role : *it) {
        if (!role.is_object() || jsonStrOr(role, "roleName") != shared.sso_role_name) continue;
        const std::string cred_url = base + "/federation/credentials?account_id=" +
                                     formUrlEncode(shared.sso_account_id) + "&role_name=" +
                                     formUrlEncode(shared.sso_role_name);
        auto credentials = ssoGet(cred_url);
        if (!credentials) return credentials.error();
        if (!credentials.value().contains("roleCredentials") ||
            !credentials.value()["roleCredentials"].is_object()) {
          return Error::make(ErrorDomain::Credential, "AWS_SSO_FAILED",
                             "AWS SSO returned no roleCredentials", false);
        }
        const auto& rc = credentials.value()["roleCredentials"];
        AwsTemporaryCredential temp;
        temp.access_key = jsonStrOr(rc, "accessKeyId");
        temp.secret_key = jsonStrOr(rc, "secretAccessKey");
        temp.session_token = jsonStrOr(rc, "sessionToken");
        if (auto exp = rc.find("expiration"); exp != rc.end() && exp->is_number()) {
          const double value = exp->get<double>();
          temp.expires_at = static_cast<int64_t>(value > 1e11 ? value / 1000.0 : value);
        }
        if (temp.access_key.empty() || temp.secret_key.empty() || temp.session_token.empty()) {
          return Error::make(ErrorDomain::Credential, "AWS_SSO_FAILED",
                             "AWS SSO returned an invalid temporary credential", false);
        }
        return temp;
      }
    }
    next_token = jsonStrOr(roles.value(), "nextToken");
    if (next_token.empty()) break;
  }
  return Error::make(ErrorDomain::Credential, "AWS_SSO_FAILED",
                     "AWS SSO role '" + shared.sso_role_name + "' was not found for account '" +
                         shared.sso_account_id + "'",
                     false);
}


}  // namespace dsh::llm::detail
