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

namespace {

// 最小 AWS INI 读取（~/.aws/credentials 与 ~/.aws/config），避免为静态凭据引入 SDK。
std::map<std::string, std::string> readAwsIniSection(const std::filesystem::path& path, const std::string& section,
                                                      bool* section_found = nullptr) {
  std::ifstream in(path);
  std::map<std::string, std::string> out;
  if (section_found != nullptr) *section_found = false;
  if (!in.is_open()) return out;
  auto trim = [](std::string s) {
    const size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string{};
    const size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
  };
  std::string line, current;
  while (std::getline(in, line)) {
    const std::string t = trim(line);
    if (t.empty() || t[0] == '#' || t[0] == ';') continue;
    if (t.front() == '[' && t.back() == ']') {
      current = trim(t.substr(1, t.size() - 2));
      if (current == section && section_found != nullptr) *section_found = true;
      continue;
    }
    if (current != section) continue;
    const size_t eq = t.find('=');
    if (eq == std::string::npos) continue;
    // AWS INI 的键名大小写不敏感，统一小写便于后续查询。
    std::string key = trim(t.substr(0, eq));
    for (char& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    out[key] = trim(t.substr(eq + 1));
  }
  return out;
}

std::mutex gAwsCredentialCacheMutex;
std::map<std::string, AwsTemporaryCredential> gAwsCredentialCache;

// 对查询串按 SigV4 规范做编码值排序（STS GetCallerIdentity 的 URL 自带查询串）。
std::string canonicalAwsQuery(std::string_view query) {
  std::vector<std::string> parts;
  size_t pos = 0;
  while (pos <= query.size()) {
    const size_t amp = query.find('&', pos);
    const std::string_view part = query.substr(pos, amp == std::string_view::npos ? std::string_view::npos : amp - pos);
    if (!part.empty()) parts.emplace_back(part);
    if (amp == std::string_view::npos) break;
    pos = amp + 1;
  }
  std::sort(parts.begin(), parts.end());
  std::string out;
  for (const auto& part : parts) {
    if (!out.empty()) out.push_back('&');
    out += part;
  }
  return out;
}

// role_arn + source_profile：用源 profile 的 AK/SK 调 STS AssumeRole 换临时凭据。
Result<AwsTemporaryCredential> awsStsAssumeRole(net::IHttpTransport& transport, std::string_view region,
                                                const std::string& role_arn, const std::string& session_name,
                                                const std::string& external_id,
                                                const AwsTemporaryCredential& source, std::stop_token stop) {
  std::string form = "Action=AssumeRole&Version=2011-06-15&RoleArn=" + formUrlEncode(role_arn) +
                     "&RoleSessionName=" + formUrlEncode(session_name);
  if (!external_id.empty()) form += "&ExternalId=" + formUrlEncode(external_id);
  net::HttpRequest req;
  req.method = "POST";
  req.url = awsStsEndpoint(region);
  req.headers.emplace_back("Accept", "application/xml");
  req.headers.emplace_back("Content-Type", "application/x-www-form-urlencoded");
  req.body = std::move(form);
  req.connect_timeout_ms = 8'000;
  req.idle_timeout_ms = 12'000;
  req.allow_redirects = false;
  signAwsRequest(req, source.access_key, source.secret_key, source.session_token, region, "sts");
  auto res = transport.sendBuffered(req, stop, 512u * 1024u);
  if (!res) return res.error();
  if (res.value().first.status_code < 200 || res.value().first.status_code >= 300) {
    return Error::make(ErrorDomain::Credential, "ASSUME_ROLE_FAILED",
                       "STS AssumeRole answered " + std::to_string(res.value().first.status_code), false);
  }
  const std::string body = res.value().second;
  AwsTemporaryCredential out;
  out.access_key = xmlTagText(body, "AccessKeyId");
  out.secret_key = xmlTagText(body, "SecretAccessKey");
  out.session_token = xmlTagText(body, "SessionToken");
  parseUtcDateTime(xmlTagText(body, "Expiration"), out.expires_at);
  if (out.access_key.empty() || out.secret_key.empty()) {
    return Error::make(ErrorDomain::Credential, "ASSUME_ROLE_FAILED",
                       "STS AssumeRole returned no usable credentials", false);
  }
  return out;
}

// WebIdentity：用 token 文件内容向 STS 换取临时 AK/SK/SessionToken。
Result<AwsTemporaryCredential> awsStsAssumeRoleWithWebIdentity(
    net::IHttpTransport& transport, std::string_view region, const std::string& role_arn,
    const std::string& session_name, const std::string& token, std::stop_token stop) {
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
  auto res = transport.sendBuffered(req, stop, 512u * 1024u);
  if (!res) return res.error();
  if (res.value().first.status_code < 200 || res.value().first.status_code >= 300) {
    return Error::make(ErrorDomain::Credential, "WEB_IDENTITY_FAILED",
                       "STS AssumeRoleWithWebIdentity answered " + std::to_string(res.value().first.status_code), false);
  }
  const std::string body = res.value().second;
  AwsTemporaryCredential out;
  out.access_key = xmlTagText(body, "AccessKeyId");
  out.secret_key = xmlTagText(body, "SecretAccessKey");
  out.session_token = xmlTagText(body, "SessionToken");
  parseUtcDateTime(xmlTagText(body, "Expiration"), out.expires_at);
  if (out.access_key.empty() || out.secret_key.empty()) {
    return Error::make(ErrorDomain::Credential, "WEB_IDENTITY_FAILED",
                       "STS AssumeRoleWithWebIdentity returned no usable credentials", false);
  }
  return out;
}

// 运行 profile 的 credential_process，解析 Version/AccessKeyId/SecretAccessKey/SessionToken。
bool readAwsCredentialProcess(const std::string& command, AwsTemporaryCredential& out) {
  std::string output;
  bool timed_out = false;
  // 30s 上限：卡死的 credential_process 不能永久挂住鉴权线程（输出上限 1MB 在 runShellCommandWithTimeout 内）
  if (!runShellCommandWithTimeout(command, output, 30'000, timed_out)) return false;
  const auto doc = nlohmann::json::parse(output.begin(), output.end(), nullptr, false);
  if (!doc.is_object()) return false;
  std::string version;
  if (auto it = doc.find("Version"); it != doc.end()) {
    if (it->is_number_integer()) version = std::to_string(it->get<int>());
    else if (it->is_string()) version = it->get<std::string>();
  }
  if (version != "1") return false;
  out.access_key = jsonStrOr(doc, "AccessKeyId");
  out.secret_key = jsonStrOr(doc, "SecretAccessKey");
  out.session_token = jsonStrOr(doc, "SessionToken");
  const std::string expiration = jsonStrOr(doc, "Expiration");
  if (!expiration.empty() &&
      (!parseUtcDateTime(expiration, out.expires_at) || out.expires_at <= unixNowSeconds())) {
    return false;
  }
  return !out.access_key.empty() && !out.secret_key.empty();
}

// EC2 实例元数据：优先 IMDSv2（PUT token 后带 token 读取），IMDSv1 只读角色凭据。
Result<AwsTemporaryCredential> fetchAwsImdsCredential(
    net::IHttpTransport& transport, std::stop_token stop,
    const std::function<std::string(std::string_view)>& resolve_auth_env) {
  if (resolve_auth_env("AWS_EC2_METADATA_DISABLED") == "true") {
    return Error::make(ErrorDomain::Credential, "AWS_IMDS_FAILED",
                       "AWS EC2 instance metadata is disabled by AWS_EC2_METADATA_DISABLED", false);
  }
  std::string base = resolve_auth_env("AWS_EC2_METADATA_SERVICE_ENDPOINT");
  if (base.empty()) base = "http://169.254.169.254";
  while (!base.empty() && base.back() == '/') base.pop_back();
  const std::string cache_key = "imds|" + base;
  if (auto hit = lookupAwsCredentialCache(cache_key)) return *hit;
  std::string token;
  {
    net::HttpRequest req;
    req.method = "PUT";
    req.url = base + "/latest/api/token";
    req.headers.emplace_back("x-aws-ec2-metadata-token-ttl-seconds", "21600");
    req.connect_timeout_ms = 2'000;
    req.idle_timeout_ms = 4'000;
    req.allow_redirects = false;
    auto res = transport.sendBuffered(req, stop, 64u * 1024u);
    if (res && res.value().first.status_code >= 200 && res.value().first.status_code < 300) {
      token = trimAsciiCopy(res.value().second);
    }
  }
  auto metadataGet = [&](const std::string& path) -> Result<std::string> {
    net::HttpRequest req;
    req.method = "GET";
    req.url = base + path;
    if (!token.empty()) req.headers.emplace_back("x-aws-ec2-metadata-token", token);
    req.connect_timeout_ms = 2'000;
    req.idle_timeout_ms = 4'000;
    req.allow_redirects = false;
    auto res = transport.sendBuffered(req, stop, 128u * 1024u);
    if (!res) return res.error();
    if (res.value().first.status_code < 200 || res.value().first.status_code >= 300) {
      return Error::make(ErrorDomain::Credential, "AWS_IMDS_FAILED",
                         "AWS instance metadata endpoint answered " +
                             std::to_string(res.value().first.status_code), false);
    }
    return res.value().second;
  };
  auto roles = metadataGet("/latest/meta-data/iam/security-credentials/");
  if (!roles) return roles.error();
  std::string role = trimAsciiCopy(roles.value());
  // 多角色时 IMDS 返回多行，取第一行角色名。
  role = role.substr(0, role.find_first_of("\r\n"));
  if (role.empty()) {
    return Error::make(ErrorDomain::Credential, "AWS_IMDS_FAILED",
                       "AWS instance metadata returned no IAM role", false);
  }
  auto body = metadataGet("/latest/meta-data/iam/security-credentials/" + role);
  if (!body) return body.error();
  AwsTemporaryCredential temp;
  if (!parseAwsTemporaryCredential(body.value(), temp)) {
    return Error::make(ErrorDomain::Credential, "AWS_IMDS_FAILED",
                       "AWS instance metadata returned no usable credentials", false);
  }
  rememberAwsCredential(cache_key, temp);
  return temp;
}

// credential_source：Environment / EcsContainer / Ec2InstanceMetadata（可单独使用，也可配合 role_arn 换角色）。
Result<AwsTemporaryCredential> fetchAwsProfileCredentialSource(
    std::string source, net::IHttpTransport* transport, std::stop_token stop,
    const std::function<std::string(std::string_view)>& resolve_auth_env) {
  for (char& c : source) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (source == "environment") {
    AwsTemporaryCredential credential;
    credential.access_key = resolve_auth_env("AWS_ACCESS_KEY_ID");
    credential.secret_key = resolve_auth_env("AWS_SECRET_ACCESS_KEY");
    credential.session_token = resolve_auth_env("AWS_SESSION_TOKEN");
    if (credential.access_key.empty() || credential.secret_key.empty()) {
      return Error::make(ErrorDomain::Credential, "AWS_PROFILE_INVALID",
                         "AWS credential_source Environment requires AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY",
                         false);
    }
    return credential;
  }
  if (transport == nullptr) {
    return Error::make(ErrorDomain::Credential, "AWS_PROFILE_INVALID",
                       "AWS credential_source " + source + " requires an HTTP transport", false);
  }
  if (source == "ecscontainer") {
    auto credential = fetchAwsEcsContainerCredential(*transport, stop, resolve_auth_env);
    if (!credential) return credential.error();
    if (!credential.value().has_value()) {
      return Error::make(ErrorDomain::Credential, "AWS_PROFILE_INVALID",
                         "AWS credential_source EcsContainer requires container credential environment variables",
                         false);
    }
    return *credential.value();
  }
  if (source == "ec2instancemetadata") {
    return fetchAwsImdsCredential(*transport, stop, resolve_auth_env);
  }
  return Error::make(ErrorDomain::Credential, "AWS_PROFILE_INVALID",
                     "AWS credential_source '" + source + "' is not supported", false);
}

}  // namespace

AwsSharedProfile loadAwsNamedProfile(const std::string& profile, const std::string& credentials_file,
                                     const std::string& config_file) {
  AwsSharedProfile out;
  const std::string name = profile.empty() ? "default" : profile;
  if (!credentials_file.empty()) {
    bool found = false;
    const auto kv = readAwsIniSection(credentials_file, name, &found);
    out.found = out.found || found;
    if (auto it = kv.find("aws_access_key_id"); it != kv.end()) out.access_key = it->second;
    if (auto it = kv.find("aws_secret_access_key"); it != kv.end()) out.secret_key = it->second;
    if (auto it = kv.find("aws_session_token"); it != kv.end()) out.session_token = it->second;
    // AWS SDK 会合并 credentials/config 两份 profile：config 未写 region 时 credentials 里的 region 也生效。
    if (auto it = kv.find("region"); it != kv.end()) out.region = it->second;
    if (auto it = kv.find("role_arn"); it != kv.end()) out.role_arn = it->second;
    if (auto it = kv.find("source_profile"); it != kv.end()) out.source_profile = it->second;
    if (auto it = kv.find("role_session_name"); it != kv.end()) out.role_session_name = it->second;
    if (auto it = kv.find("external_id"); it != kv.end()) out.external_id = it->second;
    if (auto it = kv.find("credential_process"); it != kv.end()) out.credential_process = it->second;
    if (auto it = kv.find("web_identity_token_file"); it != kv.end()) out.web_identity_token_file = it->second;
    if (auto it = kv.find("credential_source"); it != kv.end()) out.credential_source = it->second;
    if (auto it = kv.find("sso_start_url"); it != kv.end()) out.sso_start_url = it->second;
    if (auto it = kv.find("sso_region"); it != kv.end()) out.sso_region = it->second;
    if (auto it = kv.find("sso_account_id"); it != kv.end()) out.sso_account_id = it->second;
    if (auto it = kv.find("sso_role_name"); it != kv.end()) out.sso_role_name = it->second;
    if (auto it = kv.find("sso_session"); it != kv.end()) out.sso_session = it->second;
  }
  if (!config_file.empty()) {
    const std::string section = name == "default" ? "default" : "profile " + name;
    bool found = false;
    const auto kv = readAwsIniSection(config_file, section, &found);
    out.found = out.found || found;
    if (auto it = kv.find("region"); it != kv.end() && !it->second.empty()) out.region = it->second;
    if (auto it = kv.find("role_arn"); it != kv.end() && !it->second.empty()) out.role_arn = it->second;
    if (auto it = kv.find("source_profile"); it != kv.end() && !it->second.empty()) out.source_profile = it->second;
    if (auto it = kv.find("role_session_name"); it != kv.end() && !it->second.empty()) out.role_session_name = it->second;
    if (auto it = kv.find("external_id"); it != kv.end() && !it->second.empty()) out.external_id = it->second;
    if (auto it = kv.find("credential_process"); it != kv.end() && !it->second.empty()) out.credential_process = it->second;
    if (auto it = kv.find("web_identity_token_file"); it != kv.end() && !it->second.empty()) out.web_identity_token_file = it->second;
    if (auto it = kv.find("credential_source"); it != kv.end() && !it->second.empty()) out.credential_source = it->second;
    if (auto it = kv.find("sso_start_url"); it != kv.end() && !it->second.empty()) out.sso_start_url = it->second;
    if (auto it = kv.find("sso_region"); it != kv.end() && !it->second.empty()) out.sso_region = it->second;
    if (auto it = kv.find("sso_account_id"); it != kv.end() && !it->second.empty()) out.sso_account_id = it->second;
    if (auto it = kv.find("sso_role_name"); it != kv.end() && !it->second.empty()) out.sso_role_name = it->second;
    if (auto it = kv.find("sso_session"); it != kv.end() && !it->second.empty()) out.sso_session = it->second;
    // sso_session 指向 config 的 [sso-session <name>] 段；profile 与 session 的 region/start_url 冲突时按 AWS SDK 报错。
    if (!out.sso_session.empty()) {
      bool session_found = false;
      const auto session = readAwsIniSection(config_file, "sso-session " + out.sso_session, &session_found);
      out.sso_session_found = session_found;
      if (session_found) {
        auto applySession = [&](const char* key, std::string& target) {
          auto it = session.find(key);
          if (it == session.end() || it->second.empty()) return;
          if (!target.empty() && target != it->second) out.sso_conflict = true;
          target = it->second;
        };
        applySession("sso_start_url", out.sso_start_url);
        applySession("sso_region", out.sso_region);
      }
    }
  }
  return out;
}

// STS 分区：中国区使用 amazonaws.com.cn，其余使用 amazonaws.com。
std::string awsStsEndpoint(std::string_view region) {
  const std::string domain = region.starts_with("cn-") ? "amazonaws.com.cn" : "amazonaws.com";
  return "https://sts." + std::string(region) + "." + domain + "/";
}

// 把 ECS 容器凭据接口返回的 JSON 转成可签名的临时 AK/SK。
bool parseAwsTemporaryCredential(std::string_view body, AwsTemporaryCredential& out) {
  const auto doc = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
  if (!doc.is_object()) return false;
  out.access_key = jsonStrOr(doc, "AccessKeyId");
  out.secret_key = jsonStrOr(doc, "SecretAccessKey");
  out.session_token = jsonStrOr(doc, "Token");
  const std::string expiration = jsonStrOr(doc, "Expiration");
  if (!expiration.empty()) parseUtcDateTime(expiration, out.expires_at);
  return !out.access_key.empty() && !out.secret_key.empty();
}

std::optional<AwsTemporaryCredential> lookupAwsCredentialCache(const std::string& source) {
  const int64_t now = unixNowSeconds();
  std::scoped_lock lock(gAwsCredentialCacheMutex);
  const auto it = gAwsCredentialCache.find(source);
  if (it == gAwsCredentialCache.end()) return std::nullopt;
  if (it->second.expires_at > now + kTokenRefreshSkewSeconds) return it->second;
  gAwsCredentialCache.erase(it);
  return std::nullopt;
}

void rememberAwsCredential(const std::string& source, const AwsTemporaryCredential& credential) {
  if (credential.expires_at <= unixNowSeconds() + kTokenRefreshSkewSeconds) return;
  std::scoped_lock lock(gAwsCredentialCacheMutex);
  gAwsCredentialCache[source] = credential;
}

// 通用 AWS SigV4 请求签名（action 为 sts 等表单 API 的 POST 请求）。
void signAwsRequest(net::HttpRequest& req, std::string_view access_key, std::string_view secret_key,
                    std::string_view session_token, std::string_view region, std::string_view service,
                    bool include_payload_hash) {
  const size_t scheme = req.url.find("://");
  if (scheme == std::string::npos) return;
  const size_t host_begin = scheme + 3;
  const size_t path_begin = req.url.find_first_of("/?#", host_begin);
  const std::string host = req.url.substr(host_begin, (path_begin == std::string::npos ? req.url.size() : path_begin) - host_begin);
  std::string path = path_begin == std::string::npos ? "/" : req.url.substr(path_begin);
  const size_t fragment = path.find('#');
  if (fragment != std::string::npos) path.resize(fragment);
  std::string query;
  const size_t question = path.find('?');
  if (question != std::string::npos) {
    query = path.substr(question + 1);
    path.resize(question);
  }
  if (path.empty()) path = "/";
  const auto now = std::chrono::system_clock::now();
  const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
  std::tm tm{};
#ifdef _WIN32
  gmtime_s(&tm, &seconds);
#else
  gmtime_r(&seconds, &tm);
#endif
  char date[9]{};
  char amz_date[17]{};
  std::strftime(date, sizeof(date), "%Y%m%d", &tm);
  std::strftime(amz_date, sizeof(amz_date), "%Y%m%dT%H%M%SZ", &tm);
  const std::string payload_hash = crypto::sha256Hex(req.body);
  upsertHeader(req.headers, "Host", host);
  upsertHeader(req.headers, "x-amz-date", amz_date);
  if (include_payload_hash) upsertHeader(req.headers, "x-amz-content-sha256", payload_hash);
  if (!session_token.empty()) upsertHeader(req.headers, "x-amz-security-token", std::string(session_token));
  // 当前请求上的所有头都进入签名（认证头最后写入）。
  std::vector<std::pair<std::string, std::string>> canonical_entries;
  for (const auto& [name, value] : req.headers) {
    if (detail::eqAsciiIgnoreCase(name, "Authorization")) continue;
    std::string lower = name;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    canonical_entries.emplace_back(std::move(lower), value);
  }
  std::sort(canonical_entries.begin(), canonical_entries.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  std::string canonical_headers;
  std::string signed_headers;
  for (const auto& [name, value] : canonical_entries) {
    canonical_headers += name + ":" + value + "\n";
    if (!signed_headers.empty()) signed_headers.push_back(';');
    signed_headers += name;
  }
  const std::string canonical_request = req.method + "\n" + path + "\n" + canonicalAwsQuery(query) + "\n" +
                                       canonical_headers + "\n" + signed_headers + "\n" + payload_hash;
  const std::string scope = std::string(date) + "/" + std::string(region) + "/" + std::string(service) + "/aws4_request";
  const std::string string_to_sign = "AWS4-HMAC-SHA256\n" + std::string(amz_date) + "\n" + scope + "\n" +
                                    crypto::sha256Hex(canonical_request);
  auto sign = [](const std::string& key, const std::string& message) {
    const auto digest = crypto::hmacSha256(key, message);
    return std::string(reinterpret_cast<const char*>(digest.data()), digest.size());
  };
  const std::string k_date = sign("AWS4" + std::string(secret_key), date);
  const std::string k_region = sign(k_date, std::string(region));
  const std::string k_service = sign(k_region, std::string(service));
  const std::string k_signing = sign(k_service, "aws4_request");
  const std::string signature = crypto::toHexLower(crypto::hmacSha256(k_signing, string_to_sign));
  upsertHeader(req.headers, "Authorization",
               "AWS4-HMAC-SHA256 Credential=" + std::string(access_key) + "/" + scope +
                   ", SignedHeaders=" + signed_headers + ", Signature=" + signature);
}

// AWS 分区域名：中国区使用 amazonaws.com.cn，其余使用 amazonaws.com。
std::string awsServiceDomain(std::string_view region) {
  return region.starts_with("cn-") ? "amazonaws.com.cn" : "amazonaws.com";
}

// ECS 容器凭据：相对 URI 落到 169.254.170.2，完整 URI 原样请求；与入口解析共用。
Result<std::optional<AwsTemporaryCredential>> fetchAwsEcsContainerCredential(
    net::IHttpTransport& transport, std::stop_token stop,
    const std::function<std::string(std::string_view)>& resolve_auth_env) {
  const std::string relative_uri = resolve_auth_env("AWS_CONTAINER_CREDENTIALS_RELATIVE_URI");
  std::string full_uri = resolve_auth_env("AWS_CONTAINER_CREDENTIALS_FULL_URI");
  if (!relative_uri.empty()) {
    full_uri = relative_uri.starts_with("http://") || relative_uri.starts_with("https://")
                   ? relative_uri
                   : "http://169.254.170.2" + relative_uri;
  }
  if (full_uri.empty()) return std::optional<AwsTemporaryCredential>{};
  const std::string cache_key = "ecs|" + full_uri;
  if (auto hit = lookupAwsCredentialCache(cache_key)) return std::optional<AwsTemporaryCredential>{*hit};
  net::HttpRequest req;
  req.method = "GET";
  req.url = full_uri;
  req.headers.emplace_back("Accept", "application/json");
  std::string auth_token = resolve_auth_env("AWS_CONTAINER_AUTHORIZATION_TOKEN");
  const std::string auth_file = resolve_auth_env("AWS_CONTAINER_AUTHORIZATION_TOKEN_FILE");
  if (!auth_file.empty()) auth_token = trimAsciiCopy(readTextFile(auth_file));
  if (!auth_token.empty()) req.headers.emplace_back("Authorization", auth_token);
  req.connect_timeout_ms = 5'000;
  req.idle_timeout_ms = 8'000;
  req.allow_redirects = false;
  auto res = transport.sendBuffered(req, stop, 512u * 1024u);
  if (!res) return res.error();
  const int status = res.value().first.status_code;
  if (status < 200 || status >= 300) {
    return Error::make(ErrorDomain::Credential, "ECS_CREDENTIALS_FAILED",
                       "ECS credential endpoint answered " + std::to_string(status), false);
  }
  AwsTemporaryCredential temp;
  if (!parseAwsTemporaryCredential(res.value().second, temp)) {
    return Error::make(ErrorDomain::Credential, "ECS_CREDENTIALS_FAILED",
                       "ECS credential endpoint returned no usable credentials", false);
  }
  rememberAwsCredential(cache_key, temp);
  return std::optional<AwsTemporaryCredential>{std::move(temp)};
}

// profile 凭据解析（AWS SDK 优先级）：role_arn+source_profile → 静态 AK/SK → web_identity → credential_process。
Result<std::optional<AwsTemporaryCredential>> resolveAwsProfileCredential(
    const std::string& profile_name,
    const std::function<AwsSharedProfile(const std::string&)>& load_profile,
    const std::function<std::string(std::string_view)>& resolve_auth_env,
    net::IHttpTransport* transport, std::stop_token stop) {
  std::vector<std::string> stack;
  std::function<Result<std::optional<AwsTemporaryCredential>>(const std::string&, int)> resolve =
      [&](const std::string& name, int depth) -> Result<std::optional<AwsTemporaryCredential>> {
    if (depth > 8) {
      return Error::make(ErrorDomain::Credential, "AWS_PROFILE_INVALID",
                         "AWS profile source_profile chain is too deep", false);
    }
    if (std::find(stack.begin(), stack.end(), name) != stack.end()) {
      return Error::make(ErrorDomain::Credential, "AWS_PROFILE_INVALID",
                         "AWS profile source_profile cycle at '" + name + "'", false);
    }
    const AwsSharedProfile shared = load_profile(name);
    if (!shared.found) {
      return Error::make(ErrorDomain::Credential, "AWS_PROFILE_INVALID",
                         "AWS profile '" + name + "' was not found", false);
    }
    stack.push_back(name);
    auto done = [&](Result<std::optional<AwsTemporaryCredential>> result) {
      stack.pop_back();
      return result;
    };
    // role_arn 换临时凭据：source_profile 与 credential_source 两条来源共用这里的 STS AssumeRole。
    auto assumeRole = [&](const AwsTemporaryCredential& source) -> Result<std::optional<AwsTemporaryCredential>> {
      if (transport == nullptr) {
        return Error::make(ErrorDomain::Credential, "ASSUME_ROLE_FAILED",
                           "AWS STS AssumeRole requires an HTTP transport", false);
      }
      std::string region = resolve_auth_env("AWS_REGION");
      if (region.empty()) region = resolve_auth_env("AWS_DEFAULT_REGION");
      if (region.empty()) region = shared.region;
      if (region.empty()) region = "us-east-1";
      const std::string session_name = shared.role_session_name.empty() ? "dsh-session" : shared.role_session_name;
      const std::string cache_key = "assume-role|" + region + "|" + shared.role_arn + "|" + session_name +
                                    "|" + shared.external_id + "|" + source.access_key;
      if (auto hit = lookupAwsCredentialCache(cache_key)) return std::optional<AwsTemporaryCredential>{*hit};
      auto assumed = awsStsAssumeRole(*transport, region, shared.role_arn, session_name,
                                      shared.external_id, source, stop);
      if (!assumed) return assumed.error();
      rememberAwsCredential(cache_key, assumed.value());
      return std::optional<AwsTemporaryCredential>{assumed.value()};
    };
    if (!shared.role_arn.empty() && !shared.source_profile.empty()) {
      auto source = resolve(shared.source_profile, depth + 1);
      if (!source) return done(source.error());
      if (!source.value().has_value()) {
        return done(Error::make(ErrorDomain::Credential, "AWS_PROFILE_INVALID",
                                "AWS source_profile '" + shared.source_profile + "' did not resolve credentials", false));
      }
      return done(assumeRole(*source.value()));
    }
    // SSO profile：sso_start_url/sso_session 等任一 SSO 字段存在时走 SSO 凭据链。
    const bool has_sso = !shared.sso_start_url.empty() || !shared.sso_region.empty() ||
                         !shared.sso_account_id.empty() || !shared.sso_role_name.empty() ||
                         !shared.sso_session.empty();
    if (has_sso) {
      if (transport == nullptr) {
        return done(Error::make(ErrorDomain::Credential, "AWS_SSO_FAILED",
                                "AWS SSO requires an HTTP transport", false));
      }
      const std::string cache_key = "sso|" + shared.sso_region + "|" + shared.sso_start_url + "|" +
                                    shared.sso_session + "|" + shared.sso_account_id + "|" + shared.sso_role_name;
      if (auto hit = lookupAwsCredentialCache(cache_key)) {
        return done(std::optional<AwsTemporaryCredential>{*hit});
      }
      auto credential = fetchAwsSsoCredential(*transport, stop, shared, resolve_auth_env);
      if (!credential) return done(credential.error());
      rememberAwsCredential(cache_key, credential.value());
      return done(std::optional<AwsTemporaryCredential>{credential.value()});
    }
    if (!shared.credential_source.empty()) {
      auto source = fetchAwsProfileCredentialSource(shared.credential_source, transport, stop, resolve_auth_env);
      if (!source) return done(source.error());
      // 没有 role_arn 时 credential_source 直接作为最终凭据（AWS SDK isCredentialSourceWithoutRoleArn）。
      if (shared.role_arn.empty()) {
        return done(std::optional<AwsTemporaryCredential>{source.value()});
      }
      return done(assumeRole(source.value()));
    }
    if (!shared.role_arn.empty() && shared.web_identity_token_file.empty()) {
      return done(Error::make(ErrorDomain::Credential, "AWS_PROFILE_INVALID",
                              "AWS profile role_arn requires source_profile, credential_source or web_identity_token_file",
                              false));
    }
    if (!shared.access_key.empty() && !shared.secret_key.empty()) {
      AwsTemporaryCredential credential;
      credential.access_key = shared.access_key;
      credential.secret_key = shared.secret_key;
      credential.session_token = shared.session_token;
      return done(std::optional<AwsTemporaryCredential>{std::move(credential)});
    }
    if (!shared.web_identity_token_file.empty()) {
      if (shared.role_arn.empty()) {
        return done(Error::make(ErrorDomain::Credential, "AWS_PROFILE_INVALID",
                                "AWS profile web_identity_token_file requires role_arn", false));
      }
      if (transport == nullptr) {
        return done(Error::make(ErrorDomain::Credential, "WEB_IDENTITY_FAILED",
                                "AWS STS AssumeRoleWithWebIdentity requires an HTTP transport", false));
      }
      const std::string token = trimAsciiCopy(readTextFile(shared.web_identity_token_file));
      if (token.empty()) {
        return done(Error::make(ErrorDomain::Credential, "WEB_IDENTITY_FAILED",
                                "AWS web identity token file is empty", false));
      }
      std::string region = resolve_auth_env("AWS_REGION");
      if (region.empty()) region = resolve_auth_env("AWS_DEFAULT_REGION");
      if (region.empty()) region = shared.region;
      if (region.empty()) region = "us-east-1";
      const std::string session_name = shared.role_session_name.empty() ? "dsh-session" : shared.role_session_name;
      const std::string cache_key = "web-identity|" + region + "|" + shared.role_arn + "|" +
                                    session_name + "|" + shared.web_identity_token_file;
      if (auto hit = lookupAwsCredentialCache(cache_key)) {
        return done(std::optional<AwsTemporaryCredential>{*hit});
      }
      auto assumed = awsStsAssumeRoleWithWebIdentity(*transport, region, shared.role_arn, session_name, token, stop);
      if (!assumed) return done(assumed.error());
      rememberAwsCredential(cache_key, assumed.value());
      return done(std::optional<AwsTemporaryCredential>{assumed.value()});
    }
    if (!shared.credential_process.empty()) {
      AwsTemporaryCredential credential;
      if (!readAwsCredentialProcess(shared.credential_process, credential)) {
        return done(Error::make(ErrorDomain::Credential, "CREDENTIAL_PROCESS_FAILED",
                                "AWS credential_process for profile '" + name +
                                    "' returned invalid or expired credentials", false));
      }
      return done(std::optional<AwsTemporaryCredential>{std::move(credential)});
    }
    return done(std::optional<AwsTemporaryCredential>{});
  };
  return resolve(profile_name, 0);
}

}  // namespace dsh::llm::detail
