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

namespace dsh::llm {

namespace {

void upsertHeader(std::vector<std::pair<std::string, std::string>>& headers,
                  std::string_view name, std::string value) {
  for (auto& [existing_name, existing_value] : headers) {
    if (detail::eqAsciiIgnoreCase(existing_name, name)) {
      existing_value = std::move(value);
      return;
    }
  }
  headers.emplace_back(std::string(name), std::move(value));
}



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
std::string readTextFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) return {};
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string trimAsciiCopy(std::string_view text) {
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) text.remove_prefix(1);
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.remove_suffix(1);
  return std::string(text);
}

std::string formUrlEncode(std::string_view value) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(value.size() * 3);
  for (unsigned char c : value) {
    if (std::isalnum(c) != 0 || c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 0x0f]);
    }
  }
  return out;
}

std::string xmlTagText(std::string_view xml, std::string_view tag) {
  const std::string open = "<" + std::string(tag) + ">";
  const std::string close = "</" + std::string(tag) + ">";
  const size_t begin = xml.find(open);
  if (begin == std::string_view::npos) return {};
  const size_t start = begin + open.size();
  const size_t end = xml.find(close, start);
  if (end == std::string_view::npos) return {};
  return std::string(xml.substr(start, end - start));
}

struct AwsTemporaryCredential {
  std::string access_key;
  std::string secret_key;
  std::string session_token;
  int64_t expires_at = 0;  // UTC 秒；AWS/Google 临时凭据到期时间
};

int64_t unixNowSeconds() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch()).count();
}

// 解析 ISO8601 基本格式（2026-01-02T03:04:05Z / 带小数秒），统一转 UTC 秒。
bool parseUtcDateTime(std::string_view text, int64_t& out) {
  int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
  const std::string value(text);
  if (std::sscanf(value.c_str(), "%d-%d-%dT%d:%d:%d", &year, &month, &day, &hour, &minute, &second) != 6) {
    return false;
  }
  std::tm tm{};
  tm.tm_year = year - 1900;
  tm.tm_mon = month - 1;
  tm.tm_mday = day;
  tm.tm_hour = hour;
  tm.tm_min = minute;
  tm.tm_sec = second;
#ifdef _WIN32
  const std::time_t seconds = _mkgmtime(&tm);
#else
  const std::time_t seconds = timegm(&tm);
#endif
  if (seconds == static_cast<std::time_t>(-1)) return false;
  out = static_cast<int64_t>(seconds);
  return true;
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

// 临时凭据默认提前 60 秒刷新，避免请求签名时恰好过期。
constexpr int64_t kTokenRefreshSkewSeconds = 60;

std::mutex gAwsCredentialCacheMutex;
std::map<std::string, AwsTemporaryCredential> gAwsCredentialCache;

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

// 通用 AWS SigV4 请求签名（action 为 sts 等表单 API 的 POST 请求）。
void signAwsRequest(net::HttpRequest& req, std::string_view access_key, std::string_view secret_key,
                    std::string_view session_token, std::string_view region, std::string_view service,
                    bool include_payload_hash = true) {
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

// 通过系统 shell 执行命令并收集 stdout；返回命令是否以 0 退出。
bool runShellCommand(const std::string& command, std::string& output) {
#ifdef _WIN32
  FILE* pipe = _popen(command.c_str(), "rb");
#else
  FILE* pipe = popen(command.c_str(), "r");
#endif
  if (pipe == nullptr) return false;
  char buffer[4096];
  while (const size_t n = std::fread(buffer, 1, sizeof(buffer), pipe)) output.append(buffer, n);
#ifdef _WIN32
  const int status = _pclose(pipe);
#else
  const int status = pclose(pipe);
#endif
  if (status != 0) return false;
  return true;
}

#ifdef _WIN32
// 在父进程环境基础上覆盖给定变量，返回 CreateProcessW 需要的双 NUL 结尾环境块（不改进程全局环境）。
std::vector<wchar_t> buildChildEnvBlock(const std::vector<std::pair<std::string, std::string>>& env) {
  auto ieq = [](std::wstring_view a, std::wstring_view b) {
    return a.size() == b.size() && _wcsnicmp(a.data(), b.data(), a.size()) == 0;
  };
  std::vector<std::wstring> entries;
  std::vector<bool> overridden(env.size(), false);
  if (LPWCH block = GetEnvironmentStringsW()) {
    for (const wchar_t* p = block; *p != L'\0'; p += wcslen(p) + 1) {
      std::wstring entry(p);
      const size_t eq = entry.find(L'=');
      const std::wstring name = eq == std::wstring::npos ? entry : entry.substr(0, eq);
      bool replaced = false;
      for (size_t i = 0; i < env.size(); ++i) {
        if (!ieq(name, utf::utf8ToWide(env[i].first))) continue;
        entries.push_back(utf::utf8ToWide(env[i].first) + L"=" + utf::utf8ToWide(env[i].second));
        overridden[i] = true;
        replaced = true;
        break;
      }
      if (!replaced) entries.push_back(std::move(entry));
    }
    FreeEnvironmentStringsW(block);
  }
  for (size_t i = 0; i < env.size(); ++i) {
    if (!overridden[i]) entries.push_back(utf::utf8ToWide(env[i].first) + L"=" + utf::utf8ToWide(env[i].second));
  }
  // CreateProcessW 要求环境块按名称（不区分大小写）排序
  std::sort(entries.begin(), entries.end(), [](const std::wstring& a, const std::wstring& b) {
    return _wcsicmp(a.c_str(), b.c_str()) < 0;
  });
  std::vector<wchar_t> out;
  for (const auto& e : entries) {
    out.insert(out.end(), e.begin(), e.end());
    out.push_back(L'\0');
  }
  out.push_back(L'\0');
  return out;
}
#endif

// 带超时的命令执行（Windows：CreateProcessW + 匿名管道读 stdout，超时 TerminateProcess）。
// env 非空时只为该子进程构造环境块（不改进程全局环境）。
bool runShellCommandWithTimeout(const std::string& command, std::string& output, int64_t timeout_ms,
                                bool& timed_out,
                                const std::vector<std::pair<std::string, std::string>>& env = {}) {
  timed_out = false;
#ifdef _WIN32
  if (timeout_ms <= 0 && env.empty()) return runShellCommand(command, output);
  SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  HANDLE read_pipe = nullptr;
  HANDLE write_pipe = nullptr;
  if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) return false;
  SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  si.hStdOutput = write_pipe;
  si.hStdError = write_pipe;
  si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  PROCESS_INFORMATION pi{};
  std::wstring cmdline = L"cmd.exe /d /s /c \"" + utf::utf8ToWide(command) + L"\"";
  // 用 Job 对象把 cmd.exe 和它派生的 helper 一起管住：只 TerminateProcess 会留下孤儿进程。
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job != nullptr) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};
    limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limit, sizeof(limit))) {
      CloseHandle(job);
      job = nullptr;
    }
  }
  std::vector<wchar_t> env_block;
  LPVOID env_ptr = nullptr;
  if (!env.empty()) {
    env_block = buildChildEnvBlock(env);
    env_ptr = env_block.data();
  }
  // 传了 UTF-16 环境块就必须带 CREATE_UNICODE_ENVIRONMENT，否则系统按 ANSI 解释
  DWORD spawn_flags = CREATE_NO_WINDOW | CREATE_SUSPENDED;
  if (env_ptr != nullptr) spawn_flags |= CREATE_UNICODE_ENVIRONMENT;
  const BOOL started = CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE, spawn_flags, env_ptr, nullptr, &si, &pi);
  CloseHandle(write_pipe);
  if (!started) {
    if (job != nullptr) CloseHandle(job);
    CloseHandle(read_pipe);
    return false;
  }
  // 入不了 Job 就放弃 Job，保证 stop_child 退回 TerminateProcess（否则 TerminateJobObject 打空）。
  if (job != nullptr && !AssignProcessToJobObject(job, pi.hProcess)) {
    CloseHandle(job);
    job = nullptr;
  }
  if (ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
    TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, 2000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (job != nullptr) CloseHandle(job);
    CloseHandle(read_pipe);
    return false;
  }
  const auto deadline = timeout_ms > 0 ? std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms)
                                        : std::chrono::steady_clock::time_point::max();
  constexpr size_t kMaxOutputBytes = 1024u * 1024u;
  bool overflow = false;
  auto stop_child = [&] {
    if (job != nullptr) TerminateJobObject(job, 1);
    else TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, 2000);
  };
  char chunk[4096];
  for (;;) {
    // 截止时间每轮先查：管道持续可读时也不能绕过超时。
    if (std::chrono::steady_clock::now() >= deadline) {
      timed_out = true;
      stop_child();
      break;
    }
    DWORD available = 0;
    if (PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &available, nullptr) && available > 0) {
      DWORD read = 0;
      if (ReadFile(read_pipe, chunk, sizeof(chunk), &read, nullptr) && read > 0) {
        output.append(chunk, read);
        if (output.size() > kMaxOutputBytes) {
          overflow = true;
          stop_child();
          break;
        }
        continue;
      }
    }
    if (WaitForSingleObject(pi.hProcess, 20) == WAIT_OBJECT_0) {
      // 进程已退出：把管道里的剩余内容读空再收尾。
      while (PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &available, nullptr) && available > 0) {
        DWORD read = 0;
        if (!ReadFile(read_pipe, chunk, sizeof(chunk), &read, nullptr) || read == 0) break;
        output.append(chunk, read);
      }
      break;
    }
  }
  DWORD exit_code = 1;
  GetExitCodeProcess(pi.hProcess, &exit_code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  if (job != nullptr) CloseHandle(job);
  CloseHandle(read_pipe);
  return !timed_out && !overflow && exit_code == 0;
#else
  // POSIX：fork + pipe 捕获 stdout/stderr，poll 轮询 deadline，超时杀进程组，输出上限 1MB。
  // env 非空时在 fork 前拼好 NAME=VALUE 列表，子进程只替换 environ 指针后 exec（不改进程全局环境）。
  int pipefd[2]{-1, -1};
  if (::pipe(pipefd) != 0) return false;
  std::vector<std::string> env_storage;
  if (!env.empty()) {
    for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
      const std::string_view entry(*e);
      const size_t eq = entry.find('=');
      const std::string_view name = entry.substr(0, eq);
      bool overridden = false;
      for (const auto& [k, v] : env) {
        if (k == name) { overridden = true; break; }
      }
      if (!overridden) env_storage.emplace_back(entry);
    }
    for (const auto& [k, v] : env) env_storage.push_back(k + "=" + v);
  }
  std::vector<char*> envp;
  envp.reserve(env_storage.size() + 1);
  for (auto& e : env_storage) envp.push_back(e.data());
  envp.push_back(nullptr);
  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    return false;
  }
  if (pid == 0) {
    ::setpgid(0, 0);
    ::dup2(pipefd[1], STDOUT_FILENO);
    ::dup2(pipefd[1], STDERR_FILENO);
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    if (!env.empty()) ::environ = envp.data();
    const char* argv[] = {"sh", "-c", command.c_str(), nullptr};
    ::execvp("sh", const_cast<char* const*>(argv));
    ::_exit(127);
  }
  ::close(pipefd[1]);
  const auto deadline = timeout_ms > 0 ? std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms)
                                        : std::chrono::steady_clock::time_point::max();
  constexpr size_t kMaxOutputBytes = 1024u * 1024u;
  bool overflow = false;
  bool exited = false;
  int status = 0;
  char chunk[4096];
  auto readSome = [&]() -> bool {
    const ssize_t n = ::read(pipefd[0], chunk, sizeof(chunk));
    if (n <= 0) return false;
    output.append(chunk, static_cast<size_t>(n));
    if (output.size() > kMaxOutputBytes) { overflow = true; return false; }
    return true;
  };
  bool pipe_eof = false;
  while (true) {
    // deadline 在循环顶检查：高频输出（读后 continue）也不能绕过超时
    if (std::chrono::steady_clock::now() >= deadline) { timed_out = true; break; }
    if (!pipe_eof) {
      struct pollfd pfd{pipefd[0], POLLIN, 0};
      const int pr = ::poll(&pfd, 1, 20);
      if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
        if (readSome()) continue;
        if (overflow) break;
        pipe_eof = true;  // 读端 EOF：不再 poll（POLLHUP 会让 poll 立即返回导致空转），改为短暂等待子进程
      }
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const pid_t w = ::waitpid(pid, &status, WNOHANG);
    if (w == pid) { exited = true; break; }
  }
  // 进程退出后把管道里剩余的输出读空（退出与 waitpid 之间写入的可能还在缓冲里）
  if (exited && !overflow) {
    struct pollfd pfd{pipefd[0], POLLIN, 0};
    while (!overflow && ::poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
      if (!readSome()) break;
    }
  }
  if (timed_out || overflow) {
    ::kill(-pid, SIGKILL);
    ::kill(pid, SIGKILL);
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    exited = true;
  }
  ::close(pipefd[0]);
  return exited && !timed_out && !overflow && WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
}
// 临时注入环境变量执行命令（命令子进程继承），结束后恢复原值，避免污染其他线程的进程环境。
#ifdef _WIN32
bool runShellCommandWithEnv(const std::string& command,
                            const std::vector<std::pair<std::string, std::string>>& env,
                            std::string& output, int64_t timeout_ms = 0, bool* timed_out = nullptr) {
  bool command_timed_out = false;
  const bool ok = runShellCommandWithTimeout(command, output, timeout_ms, command_timed_out, env);
  if (timed_out != nullptr) *timed_out = command_timed_out;
  return ok;
}
#else
bool runShellCommandWithEnv(const std::string& command,
                            const std::vector<std::pair<std::string, std::string>>& env,
                            std::string& output, int64_t timeout_ms = 0, bool* timed_out = nullptr) {
  bool command_timed_out = false;
  const bool ok = runShellCommandWithTimeout(command, output, timeout_ms, command_timed_out, env);
  if (timed_out != nullptr) *timed_out = command_timed_out;
  return ok;
}
#endif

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


// ---- Google ADC 的最小实现：服务账号 RS256 JWT、authorized_user 刷新令牌、external_account。 ----

struct DerValue {
  const uint8_t* data = nullptr;
  size_t size = 0;
};

bool derRead(const uint8_t*& ptr, const uint8_t* end, uint8_t expected, DerValue& out) {
  if (ptr >= end || *ptr++ != expected || ptr >= end) return false;
  size_t length = *ptr++;
  if (length & 0x80u) {
    const size_t n = length & 0x7fu;
    if (n == 0 || n > 4 || static_cast<size_t>(end - ptr) < n) return false;
    length = 0;
    for (size_t i = 0; i < n; ++i) length = (length << 8) | *ptr++;
  }
  if (static_cast<size_t>(end - ptr) < length) return false;
  out = {ptr, length};
  ptr += length;
  return true;
}

using BigLimbs = std::vector<uint32_t>;

void bigTrim(BigLimbs& value) {
  while (!value.empty() && value.back() == 0) value.pop_back();
}

int bigCmp(const BigLimbs& a, const BigLimbs& b) {
  if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
  for (size_t i = a.size(); i-- > 0;) {
    if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
  }
  return 0;
}

BigLimbs bigFromBytes(std::string_view bytes) {
  BigLimbs out((bytes.size() + 3) / 4, 0);
  for (size_t i = 0; i < bytes.size(); ++i) {
    const size_t pos = bytes.size() - 1 - i;
    out[i / 4] |= static_cast<uint32_t>(static_cast<uint8_t>(bytes[pos])) << ((i % 4) * 8);
  }
  bigTrim(out);
  return out;
}

std::string bigToBytes(const BigLimbs& value, size_t length) {
  std::string out(length, '\0');
  for (size_t i = 0; i < length; ++i) {
    const size_t limb = i / 4;
    const uint32_t word = limb < value.size() ? value[limb] : 0u;
    out[length - 1 - i] = static_cast<char>((word >> ((i % 4) * 8)) & 0xffu);
  }
  return out;
}

size_t bigBitLength(const BigLimbs& value) {
  if (value.empty()) return 0;
  size_t bits = (value.size() - 1) * 32;
  uint32_t top = value.back();
  while (top != 0) {
    ++bits;
    top >>= 1;
  }
  return bits;
}

void bigSubInPlace(BigLimbs& a, const BigLimbs& b) {
  uint64_t borrow = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    const uint64_t bi = i < b.size() ? b[i] : 0u;
    const uint64_t ai = a[i];
    const uint64_t sub = bi + borrow;
    if (ai >= sub) {
      a[i] = static_cast<uint32_t>(ai - sub);
      borrow = 0;
    } else {
      a[i] = static_cast<uint32_t>((1ull << 32) + ai - sub);
      borrow = 1;
    }
  }
  bigTrim(a);
}

BigLimbs bigDoubleMod(const BigLimbs& value, const BigLimbs& mod) {
  BigLimbs out(value.size() + 1, 0);
  uint64_t carry = 0;
  for (size_t i = 0; i < value.size(); ++i) {
    const uint64_t cur = (static_cast<uint64_t>(value[i]) << 1) | carry;
    out[i] = static_cast<uint32_t>(cur);
    carry = cur >> 32;
  }
  out[value.size()] = static_cast<uint32_t>(carry);
  bigTrim(out);
  if (bigCmp(out, mod) >= 0) bigSubInPlace(out, mod);
  return out;
}

// Montgomery 乘法：用于服务账号的 RSA-SHA256 签名，避免引入外部大数依赖。
BigLimbs montMul(const BigLimbs& a, const BigLimbs& b, const BigLimbs& mod, uint32_t n0inv) {
  const size_t k = mod.size();
  std::vector<uint32_t> t(k + 2, 0);
  for (size_t i = 0; i < k; ++i) {
    const uint32_t bi = i < b.size() ? b[i] : 0u;
    uint64_t carry = 0;
    for (size_t j = 0; j < k; ++j) {
      const uint32_t aj = j < a.size() ? a[j] : 0u;
      const uint64_t cur = static_cast<uint64_t>(t[j]) + static_cast<uint64_t>(aj) * bi + carry;
      t[j] = static_cast<uint32_t>(cur);
      carry = cur >> 32;
    }
    uint64_t cur = static_cast<uint64_t>(t[k]) + carry;
    t[k] = static_cast<uint32_t>(cur);
    t[k + 1] = static_cast<uint32_t>(cur >> 32);
    const uint32_t m = t[0] * n0inv;
    carry = 0;
    for (size_t j = 0; j < k; ++j) {
      cur = static_cast<uint64_t>(t[j]) + static_cast<uint64_t>(m) * mod[j] + carry;
      t[j] = static_cast<uint32_t>(cur);
      carry = cur >> 32;
    }
    cur = static_cast<uint64_t>(t[k]) + carry;
    t[k] = static_cast<uint32_t>(cur);
    t[k + 1] += static_cast<uint32_t>(cur >> 32);
    for (size_t j = 0; j < k; ++j) t[j] = t[j + 1];
    t[k] = t[k + 1];
    t[k + 1] = 0;
  }
  BigLimbs out(t.begin(), t.end());
  bigTrim(out);
  while (bigCmp(out, mod) >= 0) bigSubInPlace(out, mod);
  out.resize(k, 0);
  return out;
}

bool parseRsaPrivateKey(const uint8_t* data, size_t size, BigLimbs& modulus, BigLimbs& exponent) {
  const uint8_t* ptr = data;
  const uint8_t* end = data + size;
  DerValue sequence;
  if (!derRead(ptr, end, 0x30, sequence)) return false;
  const uint8_t* q = sequence.data;
  const uint8_t* qend = sequence.data + sequence.size;
  DerValue version, n, e, d;
  if (!derRead(q, qend, 0x02, version) || !derRead(q, qend, 0x02, n) ||
      !derRead(q, qend, 0x02, e) || !derRead(q, qend, 0x02, d)) {
    return false;
  }
  modulus = bigFromBytes(std::string_view(reinterpret_cast<const char*>(n.data), n.size));
  exponent = bigFromBytes(std::string_view(reinterpret_cast<const char*>(d.data), d.size));
  return !modulus.empty() && !exponent.empty() && (modulus[0] & 1u) != 0;
}

bool loadRsaPrivateKeyFromPem(std::string_view pem, BigLimbs& modulus, BigLimbs& exponent) {
  const bool pkcs1 = pem.find("BEGIN RSA PRIVATE KEY") != std::string_view::npos;
  std::string base64;
  size_t pos = 0;
  while (pos <= pem.size()) {
    const size_t nl = pem.find('\n', pos);
    std::string line(pem.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos));
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.find("-----") == std::string::npos) base64 += line;
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
  const auto der = crypto::fromBase64(base64);
  if (!der.has_value() || der->empty()) return false;
  if (pkcs1) return parseRsaPrivateKey(der->data(), der->size(), modulus, exponent);
  const uint8_t* ptr = der->data();
  const uint8_t* end = ptr + der->size();
  DerValue top, version, algorithm, key;
  if (!derRead(ptr, end, 0x30, top)) return false;
  const uint8_t* q = top.data;
  const uint8_t* qend = top.data + top.size;
  if (!derRead(q, qend, 0x02, version) || !derRead(q, qend, 0x30, algorithm) ||
      !derRead(q, qend, 0x04, key)) {
    return false;
  }
  return parseRsaPrivateKey(key.data, key.size, modulus, exponent);
}

// RS256 签名：EMSA-PKCS1-v1_5 + SHA-256。
std::optional<std::vector<uint8_t>> rsaSha256Sign(std::string_view pem, std::string_view message) {
  BigLimbs modulus;
  BigLimbs exponent;
  if (!loadRsaPrivateKeyFromPem(pem, modulus, exponent)) return std::nullopt;
  const size_t k = (bigBitLength(modulus) + 7) / 8;
  static constexpr uint8_t kDigestInfo[] = {
      0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
      0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20};
  if (k < sizeof(kDigestInfo) + 32 + 11) return std::nullopt;
  const auto digest = crypto::sha256(message);
  std::string em;
  em.reserve(k);
  em.push_back('\0');
  em.push_back('\x01');
  em.append(k - 3 - sizeof(kDigestInfo) - 32, '\xff');
  em.push_back('\0');
  em.append(reinterpret_cast<const char*>(kDigestInfo), sizeof(kDigestInfo));
  em.append(reinterpret_cast<const char*>(digest.data()), digest.size());

  uint32_t inv = 1;
  for (int i = 0; i < 5; ++i) inv *= 2u - modulus[0] * inv;
  const uint32_t n0inv = 0u - inv;

  BigLimbs rmod(1, 1);
  for (size_t i = 0; i < 8 * k; ++i) rmod = bigDoubleMod(rmod, modulus);
  BigLimbs r2 = rmod;
  for (size_t i = 0; i < 8 * k; ++i) r2 = bigDoubleMod(r2, modulus);

  const BigLimbs base = bigFromBytes(em);
  const BigLimbs base_mont = montMul(base, r2, modulus, n0inv);
  BigLimbs acc = rmod;
  const size_t bits = bigBitLength(exponent);
  for (size_t bit = bits; bit-- > 0;) {
    acc = montMul(acc, acc, modulus, n0inv);
    if (((exponent[bit / 32] >> (bit % 32)) & 1u) != 0) {
      acc = montMul(acc, base_mont, modulus, n0inv);
    }
  }
  const BigLimbs one(1, 1);
  const BigLimbs signature = montMul(acc, one, modulus, n0inv);
  const std::string bytes = bigToBytes(signature, k);
  return std::vector<uint8_t>(bytes.begin(), bytes.end());
}

std::string base64UrlNoPad(std::span<const uint8_t> bytes) {
  return crypto::toBase64Url(bytes);
}



void warnOnce(const std::string& key, const std::string& message) {
  static std::mutex mu;
  static std::vector<std::string> seen;
  std::scoped_lock lk(mu);
  if (std::find(seen.begin(), seen.end(), key) != seen.end()) return;
  seen.push_back(key);
  DSH_LOG_WARN("llm", message);
}

// cacheRetention:none 时只清除 Anthropic 消息体自身会携带断点的固定位置，
// 不能递归进工具 JSON Schema，否则会误删模型可见的 cache_control 属性。
void eraseAnthropicCacheControl(nlohmann::json& body) {
  auto eraseBlocks = [](nlohmann::json& blocks) {
    if (blocks.is_object()) {
      blocks.erase("cache_control");
    } else if (blocks.is_array()) {
      for (auto& block : blocks) {
        if (block.is_object()) block.erase("cache_control");
      }
    }
  };
  if (!body.is_object()) return;
  if (body.contains("system")) eraseBlocks(body["system"]);
  if (body.contains("tools") && body["tools"].is_array()) {
    for (auto& tool : body["tools"]) {
      if (tool.is_object()) tool.erase("cache_control");
    }
  }
  if (body.contains("messages") && body["messages"].is_array()) {
    for (auto& message : body["messages"]) {
      if (message.is_object() && message.contains("content")) eraseBlocks(message["content"]);
    }
  }
}

// 将 rc.4 thinkingBudgets 映射到当前 canonical effort（xhigh/max 归入 high，与 pi-ai clampReasoning 一致）。
std::optional<int64_t> pickThinkingBudget(const compat::ThinkingBudgets& tb, std::string_view canonical_effort) {
  if (canonical_effort == "minimal") return tb.minimal;
  if (canonical_effort == "low") return tb.low;
  if (canonical_effort == "medium") return tb.medium;
  if (canonical_effort == "high" || canonical_effort == "xhigh" || canonical_effort == "max") return tb.high;
  return std::nullopt;
}

// 对应 pi-ai google-shared.ts usesGoogleThinkingLevel：Gemini 3/4、flash-latest、Gemma 4 用离散 thinkingLevel，
// 其余（含 2.5 系列）走 token 预算 thinkingBudget。
bool usesGeminiThinkingLevel(std::string_view model_id) {
  std::string id(model_id);
  for (char& c : id) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (id == "gemini-flash-latest" || id == "gemini-flash-lite-latest") return true;
  if (id.find("gemma-4") != std::string::npos || id.find("gemma4") != std::string::npos) return true;
  if (!id.starts_with("gemini-")) return false;
  size_t pos = 7;
  size_t digits_begin = pos;
  while (pos < id.size() && id[pos] >= '0' && id[pos] <= '9') ++pos;
  if (pos > digits_begin) {
    long major = 0;
    for (size_t i = digits_begin; i < pos; ++i) major = major * 10 + (id[i] - '0');
    if (major >= 4) return true;
    if (major == 3) {
      if (pos < id.size() && id[pos] == '.') {
        ++pos;
        while (pos < id.size() && id[pos] >= '0' && id[pos] <= '9') ++pos;
      }
      if (pos < id.size() && id[pos] == '-' &&
          (id.compare(pos + 1, 3, "pro") == 0 || id.compare(pos + 1, 5, "flash") == 0)) {
        return true;
      }
    }
  }
  return false;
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

// 对齐 pi-ai 1.9.0 azure-openai-config.js：Azure 主机上的裸路径/错误路径归一为 /openai/v1。
// 保留端口与查询串（上游仅在把 Azure 主机归一为 /openai/v1 时清空 search）；host:port 的主机名判定忽略端口。
std::string normalizeAzureBaseUrl(std::string base) {
  base = trimAsciiCopy(base);
  const size_t scheme = base.find("://");
  if (scheme == std::string::npos) return base;
  const size_t host_begin = scheme + 3;
  size_t host_end = base.find_first_of("/?#", host_begin);
  if (host_end == std::string::npos) host_end = base.size();
  const std::string host_port = base.substr(host_begin, host_end - host_begin);
  const size_t port_colon = host_port.find(':');
  const std::string host = port_colon == std::string::npos ? host_port : host_port.substr(0, port_colon);
  std::string rest = base.substr(host_end);
  const size_t query = rest.find_first_of("?#");
  const std::string suffix = query == std::string::npos ? std::string{} : rest.substr(query);
  std::string path = query == std::string::npos ? rest : rest.substr(0, query);
  while (!path.empty() && path.back() == '/') path.pop_back();
  auto endsWith = [](std::string_view s, std::string_view suffix_view) {
    return s.size() >= suffix_view.size() && s.substr(s.size() - suffix_view.size()) == suffix_view;
  };
  const bool azure_host = endsWith(host, ".openai.azure.com") || endsWith(host, ".cognitiveservices.azure.com") ||
                          endsWith(host, ".ai.azure.com");
  if (azure_host && (path.empty() || path == "/openai" || path == "/openai/v1/responses")) {
    return base.substr(0, host_end) + "/openai/v1";
  }
  return base.substr(0, host_end) + path + suffix;
}

enum class DeepSeekAuthOrder : uint8_t {
  ApiKeyOnly = 0,
  PreferAccountThenApiKey,
  PreferApiKeyThenAccount,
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
                              std::stop_token stop) override {
    GenerateRequest effective_req = req;
    // 在各协议序列化前统一将 File 附件块投影为只读路径句柄文本
    projectFilesToText(effective_req.messages, effective_req.resolve_file_world_path);
    compat::ModelDefinition matched_model;
    bool has_matched_model = false;
    std::shared_ptr<compat::AttachmentStore> cur_att;
    std::filesystem::path cur_home;
    std::shared_ptr<DsFilesService> cur_files;
    std::shared_ptr<DsModelsCatalog> cur_cat;
    {
      std::shared_lock lk(models_mu_);
      cur_att = attachments_;
      cur_home = dsh_home_;
      cur_files = files_service_;
      cur_cat = models_catalog_;
      for (const auto& m : profile_.models) {
        if (m.id == req.selection.model) {
          matched_model = m;
          has_matched_model = true;
          break;
        }
      }
    }
    const compat::ModelDefinition* mdef = has_matched_model ? &matched_model : nullptr;
    const bool model_disables_reasoning =
        (mdef != nullptr && mdef->reasoning_efforts_specified && !mdef->has_reasoning_efforts);
    if (mdef != nullptr && mdef->max_tokens > 0 && effective_req.selection.max_tokens > mdef->max_tokens) {
      effective_req.selection.max_tokens = mdef->max_tokens;
    }

    // 内置目录的逐模型方言/模型级 baseUrl/请求头来自 pi-ai 1.9.0 快照；自定义路由仍只使用 profile 字段。
    const CatalogProviderSpec* catalog_provider = findBuiltinProviderSpec(profile_.provider_id);
    const CatalogModelSpec* catalog_model =
        catalog_provider ? findBuiltinModelSpec(*catalog_provider, effective_req.selection.model) : nullptr;
    // rc.4 语义：route 显式声明的 api 覆盖该路由所有模型；未显式声明（api_explicit=false）则每个目录模型走自己的协议。
    // 兼容层会把缺省 protocol 归一为 openai-completions，故必须依据 api_explicit 而不是 protocol 是否为空来判断。
    const bool route_protocol_override = profile_.api_explicit && !profile_.protocol.empty();
    const std::string wire_protocol =
        route_protocol_override
            ? profile_.protocol
            : (catalog_model != nullptr && !catalog_model->protocol.empty() ? catalog_model->protocol : profile_.protocol);
    if (!isSupportedCatalogProtocol(wire_protocol)) {
      return Error::make(ErrorDomain::Llm, "UNSUPPORTED_PROTOCOL",
                         "Provider '" + profile_.provider_id + "' model '" + effective_req.selection.model +
                             "' uses pi-ai protocol '" + wire_protocol +
                             "', which this build does not implement yet",
                         false);
    }
    if (!profile_.transport.empty() && profile_.transport != "sse" && profile_.transport != "auto") {
      return Error::make(ErrorDomain::Llm, "UNSUPPORTED_TRANSPORT",
                         "Provider '" + profile_.provider_id + "' requests transport '" + profile_.transport +
                             "'; this build only implements SSE streaming",
                         false);
    }
    const bool is_azure_provider = (catalog_provider != nullptr && catalog_provider->auth == CatalogAuth::Azure);
    const bool is_azure_responses = (wire_protocol == "azure-openai-responses");
    const bool is_deepseek_messages = (wire_protocol == "deepseek-messages");
    const bool is_messages_proto = (is_deepseek_messages || wire_protocol == "anthropic-messages");
    const bool is_responses_proto = (wire_protocol == "openai-responses" || is_azure_responses);
    const bool is_gemini_proto = (wire_protocol == "google-generative-ai");
    const bool is_vertex_proto = (wire_protocol == "google-vertex");
    const bool is_bedrock_proto = (wire_protocol == "bedrock-converse-stream");
    const bool is_mistral_proto = (wire_protocol == "mistral-conversations");
    const bool is_codex_proto = (wire_protocol == "openai-codex-responses");
    const bool is_pi_messages_proto = (wire_protocol == "pi-messages");
    const bool is_interactions_proto = (wire_protocol == "google-interactions");

    // rc.4 的 baseURLEnv / {ENV} 占位符只读进程环境变量：不能从 .credentials.yaml 取同名的托管凭据（如 AZURE_OPENAI_API_KEY 之类的误用）。
    auto resolveEnvVar = [&](std::string_view name) -> std::string {
      if (name.empty()) return {};
      const std::string key(name);
      // Cloudflare 的 api-key 记录可携带 env 映射（账号 / 网关 ID）；pi-ai 把记录里的 env 并入该 provider 的解析环境
      if (credentials_ && (profile_.provider_id == "cloudflare-workers-ai" ||
                           profile_.provider_id == "cloudflare-ai-gateway")) {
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
    };
    // 认证环境同时看 CredentialStore（.credentials.yaml/.env 图层）与进程环境；rc.4 authContext 先解析凭据层。
    auto resolveAuthEnv = [&](std::string_view name) -> std::string {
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
    };
    // AWS_PROFILE 的共享凭据/config（凭证链在显式 AWS_PROFILE 时跳过 env AK/SK，与 AWS SDK 一致）。
    auto loadAwsProfileByName = [&](const std::string& profile_name) {
      std::string home = resolveAuthEnv("USERPROFILE");
      if (home.empty()) home = resolveAuthEnv("HOME");
      const std::filesystem::path base = home.empty() ? std::filesystem::path{} : std::filesystem::path(home) / ".aws";
      std::string cred_file = resolveAuthEnv("AWS_SHARED_CREDENTIALS_FILE");
      std::string config_file = resolveAuthEnv("AWS_CONFIG_FILE");
      if (cred_file.empty() && !base.empty()) cred_file = (base / "credentials").string();
      if (config_file.empty() && !base.empty()) config_file = (base / "config").string();
      return loadAwsNamedProfile(profile_name, cred_file, config_file);
    };
    auto loadAwsProfile = [&]() { return loadAwsProfileByName(resolveAuthEnv("AWS_PROFILE")); };
    std::string missing_base_url_env;
    auto expandBaseUrlEnv = [&](std::string url) -> std::string {
      const std::pair<const char*, const char*> placeholders[] = {
          {"{CLOUDFLARE_ACCOUNT_ID}", "CLOUDFLARE_ACCOUNT_ID"},
          {"{CLOUDFLARE_GATEWAY_ID}", "CLOUDFLARE_GATEWAY_ID"},
          {"{location}", "GOOGLE_CLOUD_LOCATION"},
      };
      for (const auto& [token, env_name] : placeholders) {
        const std::string marker(token);
        size_t pos = url.find(marker);
        if (pos == std::string::npos) continue;
        const std::string value = resolveEnvVar(env_name);
        if (value.empty()) {
          missing_base_url_env = env_name;
          return {};
        }
        while (pos != std::string::npos) {
          url.replace(pos, marker.size(), value);
          pos = url.find(marker, pos + value.size());
        }
      }
      return url;
    };

    std::string route_base_url = profile_.base_url;
    bool use_catalog_model_base = false;
    if (catalog_provider != nullptr) {
      // rc.4 目录路由未写 baseURL 时沿用已安装目录的端点（逐模型 baseUrl）；DSH-N 设置页会把目录默认值
      // 预填进 base_url，因此与 defaultBaseURL 相同的值同样按“未自定义”处理。
      const bool unset_or_default = profile_.base_url.empty() ||
                                    (!is_azure_provider && profile_.base_url == catalog_provider->default_base_url);
      if (is_azure_provider) {
        if (profile_.base_url.empty()) {
          route_base_url = resolveEnvVar("AZURE_OPENAI_BASE_URL");
          if (route_base_url.empty()) {
            const std::string resource = resolveEnvVar("AZURE_OPENAI_RESOURCE_NAME");
            if (!resource.empty()) route_base_url = "https://" + resource + ".openai.azure.com/openai/v1";
          }
        }
      } else if (unset_or_default && catalog_model != nullptr && !catalog_model->base_url.empty() && !is_vertex_proto) {
        route_base_url = expandBaseUrlEnv(catalog_model->base_url);
        if (!missing_base_url_env.empty()) {
          return Error::make(ErrorDomain::Llm, "MISSING_BASE_URL_ENV",
                             "Provider '" + profile_.provider_id + "' needs environment variable '" +
                                 missing_base_url_env + "' to resolve its base URL",
                             false);
        }
        use_catalog_model_base = true;
      } else if (route_base_url.empty()) {
        route_base_url = catalog_provider->default_base_url;
        use_catalog_model_base = true;
      }
    }
    if (is_azure_provider) {
      if (route_base_url.empty()) {
        return Error::make(ErrorDomain::Llm, "AZURE_BASE_URL_MISSING",
                           "Azure OpenAI base URL is required: set AZURE_OPENAI_BASE_URL or AZURE_OPENAI_RESOURCE_NAME",
                           false);
      }
      route_base_url = normalizeAzureBaseUrl(std::move(route_base_url));
    }

    compat::ModelRouteProfile effective_profile = profile_;
    effective_profile.protocol = wire_protocol;
    effective_profile.base_url = route_base_url;
    if (effective_profile.thinking_format.empty() && catalog_model != nullptr) {
      effective_profile.thinking_format = catalog_model->thinking_format;
    }
    std::string endpoint;
    if (is_azure_provider) {
      // Azure 的 base URL 可能带查询串（如 api-version 或代理参数）：只在路径部分追加协议路径，再合并原查询。
      const size_t qpos = route_base_url.find_first_of("?#");
      std::string path_part = qpos == std::string::npos ? route_base_url : route_base_url.substr(0, qpos);
      const std::string suffix_part = qpos == std::string::npos ? std::string{} : route_base_url.substr(qpos);
      while (!path_part.empty() && path_part.back() == '/') path_part.pop_back();
      if (is_azure_responses) {
        if (!path_part.ends_with("/responses")) path_part += "/responses";
        std::string api_version = resolveEnvVar("AZURE_OPENAI_API_VERSION");
        if (api_version.empty()) api_version = "v1";
        if (suffix_part.empty()) {
          endpoint = path_part + "?api-version=" + api_version;
        } else if (suffix_part.find("api-version=") != std::string::npos) {
          endpoint = path_part + suffix_part;
        } else {
          endpoint = path_part + suffix_part + (suffix_part.find('?') != std::string::npos ? "&" : "?") +
                     "api-version=" + api_version;
        }
      } else {
        // 对齐 pi-ai azure openai-completions：generic OpenAI SDK 直接 base + /chat/completions，模型字段即部署名。
        if (!path_part.ends_with("/chat/completions")) path_part += "/chat/completions";
        endpoint = path_part + suffix_part;
      }
    } else if (use_catalog_model_base) {
      // pi-ai 的 SDK 以模型的 baseUrl 字面值为前缀追加协议路径（OpenAI SDK 不再补 /v1；Copilot 无版本前缀）。
      endpoint = route_base_url;
      while (!endpoint.empty() && endpoint.back() == '/') endpoint.pop_back();
      if (wire_protocol == "openai-responses") {
        if (!endpoint.ends_with("/responses")) endpoint += "/responses";
      } else if (wire_protocol == "openai-completions") {
        if (!endpoint.ends_with("/chat/completions")) endpoint += "/chat/completions";
      } else {
        endpoint = detail::resolveRouteEndpoint(effective_profile, effective_req.selection.model);
      }
    } else {
      endpoint = detail::resolveRouteEndpoint(effective_profile, effective_req.selection.model);
    }
    std::string bedrock_region;
    bool vertex_use_adc = false;
    std::string vertex_adc_path;
    std::string vertex_project;
    std::string vertex_project_error;
    std::string vertex_location;
    nlohmann::json vertex_adc_json;
    if (is_vertex_proto) {
      auto hasCredentialValue = [&](std::string_view ref) -> bool {
        if (ref.empty()) return false;
        const std::string name(ref);
        if (!resolveAuthEnv(ref).empty()) return true;
        if (!credentials_) return false;
        auto cred = credentials_->resolve(name);
        return cred && cred.value().has_value() && !cred.value()->secret.empty();
      };
      // 交互式 api-key 登录写入的记录（records.llm-pi-ai/google-vertex）也算 api key，不能回退到 ADC
      bool has_record_api_key = false;
      if (credentials_) {
        auto rec_key = credentials_->readApiKeyRecord("llm-pi-ai/google-vertex");
        if (!rec_key) return rec_key.error();
        has_record_api_key = rec_key.value().has_value() && !rec_key.value()->empty();
      }
      const bool has_api_key = has_record_api_key || hasCredentialValue(profile_.api_key_env) ||
                               hasCredentialValue("GOOGLE_CLOUD_API_KEY");
      std::string home = resolveAuthEnv("USERPROFILE");
      if (home.empty()) home = resolveAuthEnv("HOME");
      vertex_adc_path = resolveAuthEnv("GOOGLE_APPLICATION_CREDENTIALS");
      if (vertex_adc_path.empty()) {
        if (!home.empty()) {
          const std::filesystem::path candidate =
              std::filesystem::path(home) / ".config" / "gcloud" / "application_default_credentials.json";
          if (std::filesystem::exists(candidate)) vertex_adc_path = candidate.string();
        }
        if (vertex_adc_path.empty()) {
          const std::string appdata = resolveAuthEnv("APPDATA");
          if (!appdata.empty()) {
            const std::filesystem::path candidate =
                std::filesystem::path(appdata) / "gcloud" / "application_default_credentials.json";
            if (std::filesystem::exists(candidate)) vertex_adc_path = candidate.string();
          }
        }
      }
      std::string adc_text;
      if (!vertex_adc_path.empty()) adc_text = readTextFile(vertex_adc_path);
      if (!adc_text.empty()) {
        vertex_adc_json = nlohmann::json::parse(adc_text.begin(), adc_text.end(), nullptr, false);
        if (vertex_adc_json.is_discarded()) vertex_adc_json = nlohmann::json::object();
      }
      vertex_use_adc = !has_api_key &&
                       (!resolveAuthEnv("GOOGLE_OAUTH_ACCESS_TOKEN").empty() || vertex_adc_json.is_object());
      // 无显式令牌/ADC 文件时按 google-auth ADC 语义回退 GCE metadata server（令牌在下方获取阶段实读）。
      // 显式 GOOGLE_APPLICATION_CREDENTIALS 缺失/不可读时不回退 GCE metadata（google-auth 显式 ADC 失败即失败）。
      const bool vertex_gce_metadata = !vertex_use_adc && !has_api_key && transport_ != nullptr &&
                                       resolveAuthEnv("GOOGLE_APPLICATION_CREDENTIALS").empty();
      vertex_use_adc = vertex_use_adc || vertex_gce_metadata;
      if (vertex_use_adc) {
        vertex_project = resolveAuthEnv("GOOGLE_CLOUD_PROJECT");
        if (vertex_project.empty()) vertex_project = resolveAuthEnv("GCLOUD_PROJECT");
        if (vertex_project.empty() && vertex_adc_json.is_object()) {
          vertex_project = jsonStrOr(vertex_adc_json, "project_id");
          if (vertex_project.empty()) vertex_project = jsonStrOr(vertex_adc_json, "quota_project_id");
        }
        if (vertex_project.empty() && vertex_gce_metadata) {
          auto project_or = googleGceMetadataProjectId(transport_.get(), stop, resolveAuthEnv);
          if (project_or) vertex_project = project_or.value();
          else vertex_project_error = project_or.error().message;
        }
        vertex_location = resolveAuthEnv("GOOGLE_CLOUD_LOCATION");
        if (vertex_project.empty() || vertex_location.empty()) {
          return Error::make(ErrorDomain::Credential, "MISSING_CREDENTIAL",
                             "Vertex AI ADC requires GOOGLE_CLOUD_PROJECT and GOOGLE_CLOUD_LOCATION" +
                                 (vertex_project_error.empty() ? std::string{}
                                                               : " (GCE metadata project: " + vertex_project_error + ")"),
                             false);
        }
      }
      // Vertex 的 API key（Express）模式忽略目录里的 {location} 主机占位符，走全局 aiplatform 端点；
      // 自定义 baseUrl 按 @google/genai 的 COLLECTION 语义直接拼到 publishers/google/models 之前。
      std::string custom = profile_.base_url;
      if (catalog_provider != nullptr && custom == catalog_provider->default_base_url) custom.clear();
      std::string base;
      if (vertex_use_adc) {
        base = custom.empty()
                   ? (vertex_location == "global"
                          ? std::string{"https://aiplatform.googleapis.com"}
                          : (vertex_location == "us" || vertex_location == "eu")
                                ? "https://aiplatform." + vertex_location + ".rep.googleapis.com"
                                : "https://" + vertex_location + "-aiplatform.googleapis.com")
                   : trimAsciiCopy(custom);
      } else {
        base = custom.empty() ? std::string{"https://aiplatform.googleapis.com"} : trimAsciiCopy(custom);
      }
      while (!base.empty() && base.back() == '/') base.pop_back();
      bool has_version = false;
      const size_t scheme = base.find("://");
      const size_t path_start = scheme == std::string::npos ? 0 : base.find('/', scheme + 3);
      if (path_start != std::string::npos) {
        const std::string path = base.substr(path_start);
        for (size_t pos = 0; pos < path.size();) {
          while (pos < path.size() && path[pos] == '/') ++pos;
          const size_t end = pos < path.size() ? path.find('/', pos) : std::string::npos;
          const std::string seg = path.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
          if (seg.size() >= 2 && seg[0] == 'v' && std::isdigit(static_cast<unsigned char>(seg[1])) &&
              seg.find_first_not_of("0123456789beta", 1) == std::string::npos) { has_version = true; break; }
          if (end == std::string::npos) break;
          pos = end;
        }
      }
      if (!has_version) base += "/v1";
      if (vertex_use_adc) {
        endpoint = base + "/projects/" + formUrlEncode(vertex_project) + "/locations/" +
                   formUrlEncode(vertex_location) + "/publishers/google/models/" +
                   effective_req.selection.model + ":streamGenerateContent?alt=sse";
      } else {
        endpoint = base + "/publishers/google/models/" + effective_req.selection.model + ":streamGenerateContent?alt=sse";
      }
    } else if (is_bedrock_proto) {
      const std::string env_region = [&] {
        std::string r = resolveAuthEnv("AWS_REGION");
        if (r.empty()) r = resolveAuthEnv("AWS_DEFAULT_REGION");
        if (r.empty()) r = loadAwsProfile().region;
        return r;
      }();
      std::string base;
      const bool custom_base = !profile_.base_url.empty() &&
                               (catalog_provider == nullptr || profile_.base_url != catalog_provider->default_base_url);
      if (custom_base) {
        base = trimAsciiCopy(profile_.base_url);
      } else if (!env_region.empty()) {
        base = "https://bedrock-runtime." + env_region + ".amazonaws.com";
      } else if (catalog_model != nullptr && !catalog_model->base_url.empty()) {
        base = catalog_model->base_url;
      } else {
        base = "https://bedrock-runtime.us-east-1.amazonaws.com";
      }
      while (!base.empty() && base.back() == '/') base.pop_back();
      bedrock_region = detail::bedrockArnRegion(effective_req.selection.model);
      if (bedrock_region.empty()) bedrock_region = env_region;
      if (bedrock_region.empty()) bedrock_region = detail::bedrockEndpointRegion(base);
      if (bedrock_region.empty()) bedrock_region = "us-east-1";
      endpoint = base + "/model/" + detail::awsEndpointEncode(effective_req.selection.model) + "/converse-stream";
    } else if (is_mistral_proto) {
      while (!route_base_url.empty() && route_base_url.back() == '/') route_base_url.pop_back();
      endpoint = route_base_url + "/v1/chat/completions";
    } else if (is_codex_proto) {
      std::string base = trimAsciiCopy(route_base_url);
      while (!base.empty() && base.back() == '/') base.pop_back();
      if (base.ends_with("/codex/responses")) endpoint = base;
      else if (base.ends_with("/codex")) endpoint = base + "/responses";
      else endpoint = base + "/codex/responses";
    } else if (is_pi_messages_proto) {
      std::string base = trimAsciiCopy(route_base_url);
      while (!base.empty() && base.back() == '/') base.pop_back();
      endpoint = base + "/messages";
    } else if (is_interactions_proto) {
      std::string base = trimAsciiCopy(route_base_url);
      while (!base.empty() && base.back() == '/') base.pop_back();
      endpoint = base + "/interactions:createPerUserQuota";
    }
    const std::string effective_thinking_format =
        detail::resolveEffectiveThinkingFormat(effective_profile, endpoint, model_disables_reasoning);
    const detail::ReasoningWireSpec reasoning_spec = detail::resolveReasoningWireSpec(
        wire_protocol, effective_thinking_format, mdef, effective_req.selection.reasoning_effort);

    // 对齐原版 deepseek-auth：先行解析鉴权头（同时服务于 Files API 预上传与 /models 动态目录刷新）
    bool used_account_token = false;
    SecretString resolved_secret;
    std::string resolved_env_ref;  // 实际命中的凭据引用名（决定 Anthropic 令牌走 Bearer 还是 x-api-key）
    const bool is_official_ds = (account_ != nullptr && account_->isOfficialInferenceUrl(endpoint));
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

    bool used_oauth_grant = false;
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

    bool used_aws_sigv4 = false;
    bool skip_aws_auth = false;
    bool used_google_adc = false;
    std::string google_adc_token;
    std::string aws_access_key;
    std::string aws_secret_key;
    std::string aws_session_token;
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
    std::string codex_account_id;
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
    std::vector<std::pair<std::string, std::string>> auth_headers;
    bool anthropic_oauth_beta = false;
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

    if (is_deepseek_messages && is_official_ds && cur_cat != nullptr &&
        !profile_.models_overridden && on_catalog_updated_) {
      cur_cat->revalidateInBackgroundIfStale(profile_.base_url, auth_headers, on_catalog_updated_);
    }

    // 按路由策略读取并归一化未展开的附件图像（DeepSeek 沿用 v41 网格策略，非 DeepSeek 默认单边上限 2000px）
    std::unordered_map<std::string, NormalizedImageVariant> normalized_variants;
    if (cur_att != nullptr) {
      ImageNormalizePolicy non_deepseek_policy;
      if (!is_deepseek_messages) {
        const int max_dim =
            (profile_.request_image_max_dimension > 0) ? profile_.request_image_max_dimension : 2000;
        non_deepseek_policy.cache_namespace = "std";
        non_deepseek_policy.max_grid_tokens = 0;
        non_deepseek_policy.max_width = max_dim;
        non_deepseek_policy.max_height = max_dim;
        non_deepseek_policy.max_pixels = 2048LL * 2048;
        // 整次请求 Base64 总预算 20 MiB 均摊 20 张图，按 Base64 4/3 膨胀换算单图原始字节上限（786,432 字节）
        constexpr int64_t kPiAiDefaultMaxRawImageBytes = (20LL * 1024 * 1024 / 20 / 4) * 3;
        non_deepseek_policy.max_bytes = kPiAiDefaultMaxRawImageBytes;
      }
      for (auto& msg : effective_req.messages) {
        for (auto& blk : msg.content) {
          if (blk.type != ContentBlock::Type::Image || blk.image_offloaded ||
              !blk.text.empty() || blk.image_hash.empty()) {
            continue;
          }
          const std::string att_id = canonicalAttachmentId(blk.image_hash);
          auto it = normalized_variants.find(att_id);
          if (it == normalized_variants.end()) {
            auto raw_res = cur_att->getBytes(bareSha256Hex(blk.image_hash));
            if (!raw_res) return raw_res.error();
            auto norm_res =
                is_deepseek_messages
                    ? normalizeDeepSeekRequestImage(blk.image_hash, raw_res.value(), cur_home)
                    : normalizeRequestImage(blk.image_hash, raw_res.value(), non_deepseek_policy, cur_home);
            if (!norm_res) return norm_res.error();
            it = normalized_variants.emplace(att_id, std::move(norm_res.value())).first;
          }
          if (!is_deepseek_messages) {
            blk.image_media_type = it->second.media_type;
            blk.text = crypto::toBase64(it->second.bytes);
          }
        }
      }
    }

    auto populateInlineBase64FromVariants = [&]() {
      for (auto& msg : effective_req.messages) {
        for (auto& blk : msg.content) {
          if (blk.type != ContentBlock::Type::Image || blk.image_offloaded || !blk.text.empty() ||
              blk.image_hash.empty()) {
            continue;
          }
          auto it = normalized_variants.find(canonicalAttachmentId(blk.image_hash));
          if (it != normalized_variants.end()) {
            blk.image_media_type = it->second.media_type;
            blk.text = crypto::toBase64(it->second.bytes);
          }
        }
      }
    };

    std::vector<std::pair<std::string, std::string>> used_variant_file_pairs;
    net::HttpRequest http_req;

    auto buildAttemptHttpRequest = [&](bool force_inline_images) -> Result<void> {
      used_variant_file_pairs.clear();
      nlohmann::json body_json;
      std::vector<std::string> beta_flags;

      if (is_deepseek_messages) {
        std::unordered_map<std::string, std::string> file_ids;
        bool use_files_api = (!force_inline_images && cur_files != nullptr && !normalized_variants.empty());
        if (use_files_api) {
          for (const auto& [att_id, variant] : normalized_variants) {
            auto up_res = cur_files->ensureUploaded(variant, profile_.base_url, auth_headers, stop);
            if (!up_res) {
              if (stop.stop_requested()) {
                return Error::make(ErrorDomain::Cancelled, "ABORTED", "LLM image upload cancelled");
              }
              DSH_LOG_WARN("llm", "Files API upload failed (" + up_res.error().message +
                                      "), falling back to inline Base64 for request");
              use_files_api = false;
              file_ids.clear();
              used_variant_file_pairs.clear();
              break;
            }
            file_ids.emplace(att_id, up_res.value().file_id);
            used_variant_file_pairs.emplace_back(variant.variant_id, up_res.value().file_id);
          }
        }
        if (!use_files_api && !normalized_variants.empty()) {
          populateInlineBase64FromVariants();
        }
        bool has_tool_changes = false;
        detail::MessagesWireOptions msg_opts;
        msg_opts.is_deepseek_protocol = true;
        msg_opts.include_session_log = is_official_ds;
        msg_opts.reasoning = reasoning_spec;
        if (mdef != nullptr) {
          msg_opts.system_prompt_update = mdef->system_prompt_update;
          msg_opts.tool_update = mdef->tool_update;
        }
        if (msg_opts.system_prompt_update.empty() && effective_req.selection.model == "deepseek-flash") {
          msg_opts.system_prompt_update = "in-history";
        }
        if (msg_opts.tool_update.empty() && effective_req.selection.model == "deepseek-flash") {
          msg_opts.tool_update = "addition-only";
        }
        body_json = detail::serializeDeepSeekMessagesBodyEx(
            effective_req,
            (use_files_api && !file_ids.empty()) ? &file_ids : nullptr,
            msg_opts,
            &has_tool_changes);
        if (use_files_api && !file_ids.empty()) {
          beta_flags.emplace_back("files-api-2025-04-14");
        }
        if (has_tool_changes) {
          beta_flags.emplace_back("mid-conversation-tool-changes-2026-07-01");
        }
      } else if (wire_protocol == "anthropic-messages") {
        body_json = detail::serializeAnthropicMessagesBodyEx(
            effective_req, reasoning_spec, profile_.cache_retention != "none", anthropic_oauth_beta);
        if (anthropic_oauth_beta) {
          // OAuth 令牌必须携带 Claude Code 的 oauth beta（对齐 pi-ai getBetaFeatures）
          beta_flags.emplace_back("claude-code-20250219");
          beta_flags.emplace_back("oauth-2025-04-20");
          // 且系统提示首位固定为 Claude Code 身份块（pi-ai：For OAuth tokens, we MUST include Claude Code identity）
          nlohmann::json identity_block = {
              {"type", "text"},
              {"text", "You are Claude Code, Anthropic's official CLI tool for Claude."}};
          if (body_json.contains("system") && body_json["system"].is_array()) {
            body_json["system"].insert(body_json["system"].begin(), std::move(identity_block));
          } else if (body_json.contains("system") && body_json["system"].is_string()) {
            nlohmann::json blocks = nlohmann::json::array();
            blocks.push_back(std::move(identity_block));
            blocks.push_back({{"type", "text"}, {"text", body_json["system"].get<std::string>()}});
            body_json["system"] = std::move(blocks);
          } else {
            body_json["system"] = nlohmann::json::array({std::move(identity_block)});
          }
        }
      } else if (is_gemini_proto || is_vertex_proto) {
        body_json = detail::serializeGeminiBodyEx(effective_req, reasoning_spec);
      } else if (is_responses_proto) {
        ProviderRegistry::OpenAiWireOptions resp_opts;
        resp_opts.prompt_cache_key_mode = !profile_.compat.prompt_cache_key_mode.empty()
                                              ? profile_.compat.prompt_cache_key_mode
                                              : (catalog_model != nullptr ? catalog_model->prompt_cache_key_mode : std::string{});
        body_json = detail::serializeOpenAiResponsesBodyEx(effective_req, reasoning_spec, resp_opts);
      } else if (is_codex_proto) {
        body_json = detail::serializeCodexBodyEx(effective_req, reasoning_spec);
      } else if (is_mistral_proto) {
        body_json = detail::serializeMistralBodyEx(effective_req, reasoning_spec);
      } else if (is_pi_messages_proto) {
        body_json = detail::serializePiMessagesBodyEx(effective_req, reasoning_spec, profile_.cache_retention);
      } else if (is_interactions_proto) {
        body_json = detail::serializeGoogleInteractionsBodyEx(effective_req, reasoning_spec);
      } else if (is_bedrock_proto) {
        body_json = detail::serializeBedrockBodyEx(
            effective_req, reasoning_spec, profile_.thinking_budgets, effective_req.selection.model,
            catalog_model != nullptr ? catalog_model->name : std::string{}, profile_.cache_retention);
      } else {
        const bool is_openai_direct = (endpoint.find("api.openai.com") != std::string::npos);
        const bool is_openrouter = (endpoint.find("openrouter.ai") != std::string::npos);
        ProviderRegistry::OpenAiWireOptions wire_opts;
        wire_opts.thinking_format = effective_thinking_format;
        wire_opts.use_max_completion_tokens =
            is_openai_direct || (endpoint.find("openai.azure.com") != std::string::npos);
        wire_opts.supports_reasoning_content = !is_openai_direct;
        wire_opts.prompt_cache_key_mode = !profile_.compat.prompt_cache_key_mode.empty()
                                              ? profile_.compat.prompt_cache_key_mode
                                              : (catalog_model != nullptr ? catalog_model->prompt_cache_key_mode : std::string{});
        wire_opts.requires_non_null_assistant_content =
            profile_.compat.requires_non_null_assistant_content.value_or(
                catalog_model != nullptr && catalog_model->requires_non_null_assistant_content);
        wire_opts.requires_tools_with_tool_history =
            profile_.compat.requires_tools_with_tool_history.value_or(
                catalog_model != nullptr && catalog_model->requires_tools_with_tool_history);

        body_json = detail::serializeOpenAiCompletionsBodyEx(effective_req, reasoning_spec, wire_opts);
        const bool send_cache_key =
            (wire_opts.prompt_cache_key_mode == "enabled") ||
            (wire_opts.prompt_cache_key_mode != "disabled" && is_openai_direct);
        if (send_cache_key && !effective_req.deepseek_ext.session_id.empty()) {
          std::string cache_key = effective_req.deepseek_ext.session_id;
          if (cache_key.size() > 64) cache_key.resize(64);
          body_json["prompt_cache_key"] = std::move(cache_key);
        }
        // 对齐原版 pi-ai：OpenRouter 路由下的 Anthropic 模型自动附加三段 cache_control 断点
        if (is_openrouter && effective_req.selection.model.starts_with("anthropic/") &&
            profile_.cache_retention != "none") {
          detail::applyOpenRouterAnthropicCacheControl(body_json);
        }
      }

      // Azure：请求体 model 发送部署名（AZURE_OPENAI_DEPLOYMENT_NAME_MAP 可按模型 id 覆盖，默认同名）。
      if (is_azure_provider && body_json.is_object()) {
        std::string deployment = effective_req.selection.model;
        const std::string map = resolveEnvVar("AZURE_OPENAI_DEPLOYMENT_NAME_MAP");
        size_t start = 0;
        while (!map.empty() && start <= map.size()) {
          const size_t comma = map.find(',', start);
          const std::string entry = trimAsciiCopy(map.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
          const size_t eq = entry.find('=');
          if (eq != std::string::npos && trimAsciiCopy(entry.substr(0, eq)) == effective_req.selection.model) {
            const std::string mapped = trimAsciiCopy(entry.substr(eq + 1));
            if (!mapped.empty()) deployment = mapped;
            break;
          }
          if (comma == std::string::npos) break;
          start = comma + 1;
        }
        body_json["model"] = deployment;
      }

      // rc.4 supportsLongCacheRetention：目录模型用 pi-ai 1.9.0 快照值；自定义路由按 openai-completions 的主机探测规则保守判定。
      bool supports_long_cache_retention = true;
      if (catalog_model != nullptr) {
        supports_long_cache_retention = catalog_model->supports_long_cache_retention;
      } else if (wire_protocol == "openai-completions") {
        auto has = [](std::string_view haystack, std::string_view needle) {
          return haystack.find(needle) != std::string_view::npos;
        };
        const std::string& pid_ = profile_.provider_id;
        const bool blocked = pid_ == "together" || pid_ == "cloudflare-workers-ai" || pid_ == "cloudflare-ai-gateway" ||
                             pid_ == "nvidia" || pid_ == "ant-ling" || has(route_base_url, "api.together.") ||
                             has(route_base_url, "api.cloudflare.com") || has(route_base_url, "gateway.ai.cloudflare.com") ||
                             has(route_base_url, "integrate.api.nvidia.com") || has(route_base_url, "api.ant-ling.com");
        supports_long_cache_retention = !blocked;
      }
      const bool cache_long_requested = (profile_.cache_retention == "long");
      if (cache_long_requested && !supports_long_cache_retention) {
        warnOnce("cache-long-" + profile_.provider_id,
                 "Provider=" + profile_.provider_id + " model=" + effective_req.selection.model +
                     ": cacheRetention=long is not supported by this model (supportsLongCacheRetention=false); using short retention");
      }
      if (!profile_.cache_retention.empty() && (wire_protocol == "google-generative-ai" || is_vertex_proto)) {
        warnOnce("cache-google-" + profile_.provider_id,
                 "Provider=" + profile_.provider_id +
                     ": cacheRetention is not applicable to google-generative-ai (pi-ai 1.9.0) and has no effect");
      }
      // rc.4 cacheRetention 消费：none 抑制缓存字段；long 仅在模型支持时下发 24h 保留；Anthropic 路由按显式 short/long 附加 cache_control 断点。
      if (profile_.cache_retention == "none" && body_json.is_object()) {
        body_json.erase("prompt_cache_key");
        body_json.erase("prompt_cache_retention");
        if (wire_protocol == "anthropic-messages") eraseAnthropicCacheControl(body_json);
      } else if (cache_long_requested && supports_long_cache_retention &&
                 (is_responses_proto || wire_protocol == "openai-completions")) {
        body_json["prompt_cache_retention"] = "24h";
      }
      if (wire_protocol == "anthropic-messages" &&
          (profile_.cache_retention == "short" || profile_.cache_retention == "long") && body_json.is_object()) {
        nlohmann::json cache_control = {{"type", "ephemeral"}};
        if (profile_.cache_retention == "long" && supports_long_cache_retention) cache_control["ttl"] = "1h";
        auto attachToLastBlock = [&](nlohmann::json& owner) {
          if (owner.is_object()) {
            owner["cache_control"] = cache_control;
          } else if (owner.is_array() && !owner.empty() && owner.back().is_object()) {
            owner.back()["cache_control"] = cache_control;
          }
        };
        if (body_json.contains("system")) {
          auto& sys = body_json["system"];
          if (sys.is_string()) {
            const std::string text = sys.get<std::string>();
            if (!text.empty()) {
              sys = nlohmann::json::array({{{"type", "text"}, {"text", text}, {"cache_control", cache_control}}});
            }
          } else {
            attachToLastBlock(sys);
          }
        }
        if (body_json.contains("tools")) attachToLastBlock(body_json["tools"]);
        if (body_json.contains("messages") && body_json["messages"].is_array() && !body_json["messages"].empty()) {
          auto& last_msg = body_json["messages"].back();
          const std::string role = last_msg.is_object() ? jsonStrOr(last_msg, "role") : std::string{};
          // 对齐 pi-ai：只给末尾 user/system 消息挂缓存断点；assistant 消息（预填/工具回合）不挂。
          if ((role == "user" || role == "system") && last_msg.contains("content")) {
            auto& content = last_msg["content"];
            if (content.is_string()) {
              const std::string text = content.get<std::string>();
              if (!text.empty()) {
                content = nlohmann::json::array({{{"type", "text"}, {"text", text}, {"cache_control", cache_control}}});
              }
            } else if (content.is_array() && !content.empty() && content.back().is_object()) {
              const std::string btype = jsonStrOr(content.back(), "type");
              if (btype == "text" || btype == "image" || btype == "tool_result" ||
                  btype == "tool_addition" || btype == "tool_removal") {
                content.back()["cache_control"] = cache_control;
              }
            }
          }
        }
      }
      // rc.4 thinkingBudgets：Anthropic 覆盖 thinking.budget_tokens；Gemini 预算型模型写入 thinkingBudget；其余协议给出显式诊断。
      if (!profile_.thinking_budgets.empty() && body_json.is_object()) {
        const std::optional<int64_t> budget = pickThinkingBudget(profile_.thinking_budgets, reasoning_spec.canonical_effort);
        if (wire_protocol == "anthropic-messages") {
          if (budget.has_value() && *budget > 0 && body_json.contains("thinking") && body_json["thinking"].is_object() &&
              jsonStrOr(body_json["thinking"], "type") == "enabled") {
            const int64_t room = std::max<int64_t>(1024, static_cast<int64_t>(effective_req.selection.max_tokens) - 1024);
            body_json["thinking"]["budget_tokens"] = std::min(*budget, room);
          }
        } else if (wire_protocol == "google-generative-ai" || is_vertex_proto) {
          if (body_json.contains("generationConfig") && body_json["generationConfig"].is_object() &&
              body_json["generationConfig"].contains("thinkingConfig") &&
              body_json["generationConfig"]["thinkingConfig"].is_object()) {
            auto& tc = body_json["generationConfig"]["thinkingConfig"];
            if (usesGeminiThinkingLevel(effective_req.selection.model)) {
              warnOnce("budget-level-" + profile_.provider_id + "-" + effective_req.selection.model,
                       "Provider=" + profile_.provider_id + " model=" + effective_req.selection.model +
                           ": thinkingBudgets is ignored for Gemini thinking-level models (pi-ai only honors it for thinkingBudget models)");
            } else if (budget.has_value() && *budget > 0 && tc.contains("thinkingLevel")) {
              // 预算型 Gemini：pi-ai 用 thinkingBudget 而非 thinkingLevel；用显式档位预算替换 DSH-N 原本下发的 thinkingLevel。
              tc.erase("thinkingLevel");
              tc["thinkingBudget"] = *budget;
            }
          }
        } else if (is_bedrock_proto) {
          // Bedrock 的 budget 已在 serializeBedrockBodyEx 内消费。
        } else {
          warnOnce("budget-proto-" + profile_.provider_id + "-" + wire_protocol,
                   "Provider=" + profile_.provider_id + ": thinkingBudgets is not wired for protocol '" + wire_protocol +
                       "' in this build; the configured budgets are ignored");
        }
      }

      http_req = net::HttpRequest{};
      http_req.method = "POST";
      http_req.url = endpoint;
      http_req.body = body_json.dump();
      http_req.idle_timeout_ms = effective_req.idle_timeout_ms;
      // rc.4 timeoutMs 是整次请求超时预算（pi-ai options.timeoutMs），映射到传输层总超时。
      if (profile_.timeout_ms.has_value() && *profile_.timeout_ms > 0) {
        http_req.total_timeout_ms = *profile_.timeout_ms;
      }
      http_req.allow_redirects = false;
      // 对齐原版 attributionHeaders()：所有 LLM 请求统一发送产品 User-Agent
      http_req.headers.emplace_back("User-Agent", net::defaultUserAgent());
      http_req.headers.emplace_back("Content-Type", "application/json");
      http_req.headers.emplace_back("Accept", "text/event-stream");
      if (is_bedrock_proto) upsertHeader(http_req.headers, "Accept", "application/vnd.amazon.eventstream");
      if (is_codex_proto) http_req.headers.emplace_back("originator", "pi");
      // pi-ai 目录模型自带的请求头（Copilot 客户端标识、NVIDIA NVCF 等）；协议/认证保留头稍后由认证与协议层覆盖。
      if (catalog_model != nullptr) {
        for (const auto& [hk, hv] : catalog_model->headers) {
          if (detail::eqAsciiIgnoreCase(hk, "Content-Type") || detail::eqAsciiIgnoreCase(hk, "Accept") ||
              detail::eqAsciiIgnoreCase(hk, "Authorization") || detail::eqAsciiIgnoreCase(hk, "x-api-key") ||
              detail::eqAsciiIgnoreCase(hk, "api-key")) {
            continue;
          }
          upsertHeader(http_req.headers, hk, hv);
        }
      }
      // rc.4 路由自定义请求头（llm-pi-ai.providers.<id>.headers）：排在模型自带头之后、认证头之前。
      for (const auto& [hk, hv] : profile_.headers) {
        if (hk.empty() || hv.empty()) continue;
        if (detail::eqAsciiIgnoreCase(hk, "Content-Length") || detail::eqAsciiIgnoreCase(hk, "Host") ||
            detail::eqAsciiIgnoreCase(hk, "Transfer-Encoding") || detail::eqAsciiIgnoreCase(hk, "Connection")) {
          continue;
        }
        upsertHeader(http_req.headers, hk, hv);
      }
      for (const auto& [hk, hv] : auth_headers) {
        upsertHeader(http_req.headers, hk, hv);
      }
      // Harness attribution wins：User-Agent 始终为产品标识（覆盖目录模型自带的 Copilot User-Agent）。
      upsertHeader(http_req.headers, "User-Agent", net::defaultUserAgent());
      // 协议自动头一律 upsert：与 route headers / 模型 headers 同名时替换而不是重复（rc.4 不发送重复头）。
      if (!effective_req.deepseek_ext.session_id.empty()) {
        const bool is_openrouter = (endpoint.find("openrouter.ai") != std::string::npos);
        if (is_openrouter) {
          upsertHeader(http_req.headers, "x-session-id", effective_req.deepseek_ext.session_id);
        } else if (is_responses_proto) {
          upsertHeader(http_req.headers, "session_id", effective_req.deepseek_ext.session_id);
          upsertHeader(http_req.headers, "x-client-request-id", effective_req.deepseek_ext.session_id);
        }
      }
      if (is_codex_proto) {
        upsertHeader(http_req.headers, "OpenAI-Beta", "responses=experimental");
        upsertHeader(http_req.headers, "chatgpt-account-id", codex_account_id);
        if (!effective_req.deepseek_ext.session_id.empty()) {
          upsertHeader(http_req.headers, "session-id", effective_req.deepseek_ext.session_id);
          upsertHeader(http_req.headers, "x-client-request-id", effective_req.deepseek_ext.session_id);
        }
      }
      if (is_mistral_proto && !effective_req.deepseek_ext.session_id.empty() &&
          profile_.cache_retention != "none") {
        bool has_affinity = false;
        for (const auto& [hk, hv] : http_req.headers) {
          if (detail::eqAsciiIgnoreCase(hk, "x-affinity")) { has_affinity = true; break; }
        }
        if (!has_affinity) upsertHeader(http_req.headers, "x-affinity", effective_req.deepseek_ext.session_id);
      }
      if (is_messages_proto) {
        upsertHeader(http_req.headers, "anthropic-version", "2023-06-01");
      }
      if (!beta_flags.empty()) {
        std::string joined;
        for (size_t i = 0; i < beta_flags.size(); ++i) {
          if (i > 0) joined.push_back(',');
          joined.append(beta_flags[i]);
        }
        upsertHeader(http_req.headers, "anthropic-beta", std::move(joined));
      }
      if (is_deepseek_messages && is_official_ds) {
        if (!effective_req.deepseek_ext.user_id.empty()) {
          upsertHeader(http_req.headers, "x-deepseek-harness-user-id", effective_req.deepseek_ext.user_id);
        }
        if (!effective_req.deepseek_ext.session_id.empty()) {
          upsertHeader(http_req.headers, "x-deepseek-harness-session-id", effective_req.deepseek_ext.session_id);
        }
        if (!effective_req.deepseek_ext.session_type.empty()) {
          upsertHeader(http_req.headers, "x-deepseek-harness-session-type", effective_req.deepseek_ext.session_type);
        }
        if (!effective_req.deepseek_ext.parent_session_id.empty()) {
          upsertHeader(http_req.headers, "x-deepseek-harness-subagent-parent-session-id",
                       effective_req.deepseek_ext.parent_session_id);
        }
        if (effective_req.deepseek_ext.is_compact) {
          upsertHeader(http_req.headers, "x-deepseek-harness-compact", "1");
        }
      }
      if (used_aws_sigv4) {
        detail::signAwsBedrockRequest(http_req, aws_access_key, aws_secret_key, aws_session_token, bedrock_region);
      }
      return Result<void>::success();
    };

    if (auto prep = buildAttemptHttpRequest(false); !prep) {
      return prep.error();
    }

    int64_t delay_ms = retry_.base_delay_ms;
    const bool unbounded = (retry_.mode == "always");
    bool stale_file_retried = false;
    bool delivery_accepted_notified = false;

    for (int attempt = 0; unbounded || attempt <= retry_.max_retries; ++attempt) {
      if (stop.stop_requested()) {
        return Error::make(ErrorDomain::Cancelled, "ABORTED", "LLM request cancelled");
      }

      std::string error_body;
      bool emitted_any = false;
      bool saw_finish = false;
      bool saw_message_stop = false;
      bool saw_done_marker = false;
      std::string last_finish_reason;
      struct TrackedToolCall {
        std::string name;
        std::string arguments;
      };
      std::unordered_map<int, TrackedToolCall> tracked_tool_calls;
      int text_idx = -1, reason_idx = -1, next_idx = 0;
      std::unordered_map<int, int> tool_map;
      TokenUsage messages_usage;
      OpenAiResponsesSseState responses_state;
      GeminiSseState gemini_state;
      detail::MistralSseState mistral_state;
      detail::PiMessagesSseState pi_messages_state;
      detail::GoogleInteractionsSseState interactions_state;
      detail::BedrockSseState bedrock_state;
      std::optional<Error> sse_error;

      // 仅在收到可见内容或工具调用增量时置位 emitted_any，避免 ping / message_start / error 误判
      ChunkCallback tracked_on_chunk = [&](const StreamChunk& c) {
        StreamChunk mapped;
        const StreamChunk* out = &c;
        if (anthropic_oauth_beta && wire_protocol == "anthropic-messages" &&
            c.kind == StreamChunk::Kind::ToolCallStart && !c.tool_name.empty()) {
          // pi-ai fromClaudeCodeName：Claude Code 规范大小写（Bash/Read/…）反映射回本次请求声明的工具名（大小写无关匹配）
          mapped = c;
          for (const auto& tool : effective_req.tools) {
            if (tool.name.size() != mapped.tool_name.size()) continue;
            bool same = true;
            for (size_t i = 0; i < tool.name.size(); ++i) {
              if (std::tolower(static_cast<unsigned char>(tool.name[i])) !=
                  std::tolower(static_cast<unsigned char>(mapped.tool_name[i]))) {
                same = false;
                break;
              }
            }
            if (same) {
              mapped.tool_name = tool.name;
              break;
            }
          }
          out = &mapped;
        }
        const StreamChunk& cc = *out;
        if (cc.kind == StreamChunk::Kind::TextDelta ||
            cc.kind == StreamChunk::Kind::ReasoningDelta) {
          emitted_any = true;
        } else if (cc.kind == StreamChunk::Kind::ToolCallStart) {
          emitted_any = true;
          auto& tc = tracked_tool_calls[cc.index];
          if (!cc.tool_name.empty()) tc.name = cc.tool_name;
          if (!cc.text.empty()) tc.arguments.append(cc.text);
        } else if (cc.kind == StreamChunk::Kind::ToolCallDelta) {
          emitted_any = true;
          tracked_tool_calls[cc.index].arguments.append(cc.text);
        } else if (cc.kind == StreamChunk::Kind::FinishReason) {
          saw_finish = true;
          last_finish_reason = cc.finish_reason;
        }
        on_chunk(cc);
      };

      auto onSseEvent = [&](const net::SseEvent& ev) {
        if (ev.data == "[DONE]") {
          saw_done_marker = true;
        }
        if (is_messages_proto) {
          if (ev.event == "message_stop") {
            saw_message_stop = true;
          } else if (!saw_message_stop && ev.data.find("message_stop") != std::string::npos) {
            auto pj = nlohmann::json::parse(ev.data, nullptr, false);
            if (pj.is_object() && jsonStrOr(pj, "type") == "message_stop") {
              saw_message_stop = true;
            }
          }
          detail::handleMessagesSseEvent(ev, tracked_on_chunk, messages_usage, sse_error);
        } else if (is_gemini_proto || is_vertex_proto) {
          ProviderRegistry::parseGeminiSseEvent(ev, tracked_on_chunk, gemini_state);
          if (gemini_state.stream_error.has_value()) sse_error = gemini_state.stream_error;
        } else if (is_responses_proto || is_codex_proto) {
          ProviderRegistry::parseOpenAiResponsesSseEvent(ev, tracked_on_chunk, responses_state);
          if (responses_state.stream_error.has_value()) sse_error = responses_state.stream_error;
        } else if (is_mistral_proto) {
          detail::handleMistralSseEvent(ev, tracked_on_chunk, mistral_state);
          if (mistral_state.stream_error.has_value()) sse_error = mistral_state.stream_error;
        } else if (is_pi_messages_proto) {
          detail::handlePiMessagesSseEvent(ev, tracked_on_chunk, pi_messages_state);
          if (pi_messages_state.stream_error.has_value()) sse_error = pi_messages_state.stream_error;
        } else if (is_interactions_proto) {
          detail::handleGoogleInteractionsSseEvent(ev, tracked_on_chunk, interactions_state);
          if (interactions_state.stream_error.has_value()) sse_error = interactions_state.stream_error;
        } else if (is_bedrock_proto) {
          detail::handleBedrockSseEvent(ev, tracked_on_chunk, bedrock_state);
          if (bedrock_state.stream_error.has_value()) sse_error = bedrock_state.stream_error;
        } else {
          detail::handleOpenAiCompletionsSseEvent(
              ev, tracked_on_chunk, text_idx, reason_idx, tool_map, next_idx, sse_error);
        }
      };
      net::SseParser sse(onSseEvent);
      detail::AwsEventStreamDecoder bedrock_decoder([&](std::string_view event_type, std::string_view message_type,
                                                             std::string_view payload) {
        (void)message_type;
        net::SseEvent ev;
        ev.event = std::string(event_type);
        ev.data = std::string(payload);
        onSseEvent(ev);
      });

      auto meta = transport_->sendStream(
          http_req,
          [&](std::string_view chunk) {
            if (error_body.size() < 4096) {
              error_body.append(chunk.substr(0, std::min<size_t>(chunk.size(), 4096 - error_body.size())));
            }
            if (is_bedrock_proto) bedrock_decoder.feed(chunk);
            else sse.feed(chunk);
            return !stop.stop_requested() && !sse_error.has_value();
          },
          stop);

      // 仅当本次请求确实向官方 DeepSeek 端点发送了 dsh_session_log 时才确认送达并推进水位线
      const bool uploaded_session_log =
          is_deepseek_messages && is_official_ds && !effective_req.deepseek_ext.is_compact &&
          effective_req.deepseek_ext.session_log_payload.is_object();
      if (uploaded_session_log && meta && meta.value().status_code >= 200 && meta.value().status_code < 300 &&
          !delivery_accepted_notified && effective_req.deepseek_ext.on_delivery_accepted) {
        delivery_accepted_notified = true;
        try {
          effective_req.deepseek_ext.on_delivery_accepted();
        } catch (...) {
        }
      }

      std::optional<Error> attempt_err;
      if (sse_error.has_value()) {
        attempt_err = *sse_error;
      } else if (!meta) {
        attempt_err = detail::normalizeTransportError(meta.error());
      } else if (meta.value().status_code >= 200 && meta.value().status_code < 300) {
        if (is_bedrock_proto) bedrock_decoder.finish();
        else sse.finish();
        const bool stream_completed = is_messages_proto
                                          ? (saw_message_stop || saw_finish)
                                          : (saw_finish || saw_done_marker);
        if (sse_error.has_value()) {
          attempt_err = *sse_error;
        } else if (is_bedrock_proto && bedrock_decoder.error().has_value()) {
          attempt_err = *bedrock_decoder.error();
        } else if (!emitted_any) {
          attempt_err = Error::make(ErrorDomain::Llm, "EMPTY_RESPONSE", "Provider returned an empty stream", true);
        } else if (!stream_completed) {
          attempt_err = Error::make(ErrorDomain::Llm, "STREAM_CLOSED",
                                    "Provider stream closed abruptly before completion", true);
        } else {
          // 非 max_tokens/length 截断时，校验所有已闭合工具调用参数必须为合法 JSON 对象
          const bool hit_length = (last_finish_reason == "max_tokens" || last_finish_reason == "length" ||
                                   last_finish_reason == "MAX_TOKENS");
          if (!hit_length) {
            for (const auto& [_, tc] : tracked_tool_calls) {
              std::string_view sv = tc.arguments;
              while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
                sv.remove_prefix(1);
              }
              if (sv.empty()) continue;
              const auto parsed = nlohmann::json::parse(sv, nullptr, false);
              if (parsed.is_discarded() || !parsed.is_object()) {
                const std::string detail =
                    "Tool call \"" + tc.name + "\": Tool arguments must be a valid JSON object\n\nReceived arguments:\n" +
                    tc.arguments.substr(0, std::min<size_t>(tc.arguments.size(), 512));
                attempt_err = Error::make(ErrorDomain::Llm, "INVALID_TOOL_ARGUMENTS", detail, true);
                break;
              }
            }
          }
          if (!attempt_err.has_value()) {
            return Result<void>::success();
          }
        }
      } else {
        if (used_account_token && account_ != nullptr &&
            account::DeepSeekAccountService::isTokenUnauthorizedResponse(meta.value().status_code, error_body)) {
          account_->invalidateIfTokenMatches(resolved_secret.expose());
          return Error::make(ErrorDomain::Credential, "ACCOUNT_EXPIRED",
                             "登录信息已失效，请重新登录 (DeepSeek account session expired)", false);
        }
        // 若远端提示 file_id 过期或不存在，精准剔除本地 files-v3.json 映射并立即重传重试 1 次
        if (is_deepseek_messages && cur_files != nullptr && !used_variant_file_pairs.empty() &&
            isDeepSeekStaleFileIdError(error_body)) {
          cur_files->invalidateMappings(profile_.base_url, auth_headers, used_variant_file_pairs);
          if (!stale_file_retried) {
            stale_file_retried = true;
            auto re_prep = buildAttemptHttpRequest(false);
            if (re_prep) {
              --attempt;
              continue;
            }
            if (re_prep.error().domain == ErrorDomain::Cancelled) {
              return re_prep.error();
            }
          }
        }
        attempt_err = detail::classifyHttpError(
            meta.value().status_code, error_body, meta.value().headerValue("retry-after"));
      }

      // 官方账号认证路径的额度耗尽归类为 ACCOUNT_QUOTA，对齐原版账号计费提示链路
      if (attempt_err.has_value() && used_account_token && attempt_err->code == "QUOTA") {
        attempt_err->code = "ACCOUNT_QUOTA";
      }

      DSH_LOG_WARN("llm", "Provider=" + profile_.provider_id + " model=" + effective_req.selection.model +
                              " attempt=" + std::to_string(attempt) + " error=[" + attempt_err->code + "] " +
                              attempt_err->message);

      const bool last_attempt = effective_req.disable_internal_retry || (!unbounded && attempt >= retry_.max_retries);
      if (emitted_any || last_attempt || !retry_.shouldRetry(*attempt_err)) {
        return *attempt_err;
      }

      int64_t wait_ms = std::min(delay_ms, retry_.max_delay_ms);
      if (attempt_err->retry_after_ms.has_value()) {
        wait_ms = std::max(wait_ms, *attempt_err->retry_after_ms);
      }
      wait_ms = detail::applySymmetricJitter(wait_ms, retry_.jitter_ratio);
      if (!detail::sleepInterruptible(wait_ms, stop)) {
        return Error::make(ErrorDomain::Cancelled, "ABORTED", "LLM request cancelled");
      }
      delay_ms = std::min(delay_ms * 2, retry_.max_delay_ms);
    }
    return Error::make(ErrorDomain::Llm, "RETRY_EXHAUSTED", "LLM retries exhausted");
  }

private:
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

compat::ModelDefinition makeModel(std::string id, std::string name = {},
                                  int64_t ctx = 1'048'576, int max_tok = 256'000,
                                  std::vector<std::string> modalities = {"text"}) {
  compat::ModelDefinition m;
  m.id = std::move(id);
  m.name = name.empty() ? m.id : std::move(name);
  m.context_window = ctx;
  m.max_tokens = max_tok;
  m.input_modalities = std::move(modalities);
  return m;
}

std::vector<compat::ModelDefinition> defaultDeepSeekModels() {
  auto flash = makeModel("deepseek-flash", "DeepSeek-V4.1-Flash", 1'048'576, 256'000, {"text", "image"});
  flash.system_prompt_update = "in-history";
  flash.tool_update = "addition-only";
  auto pro = makeModel("deepseek-v4-pro", "DeepSeek-V4-Pro", 1'048'576, 256'000, {"text"});
  return {std::move(flash), std::move(pro)};
}

}  // namespace

struct ProviderRegistry::CatalogBridge {
  std::mutex mu;
  ProviderRegistry* owner = nullptr;
};

ProviderRegistry::ProviderRegistry(std::shared_ptr<net::IHttpTransport> transport,
                                   std::shared_ptr<compat::CredentialStore> credentials,
                                   std::shared_ptr<account::DeepSeekAccountService> account,
                                   std::shared_ptr<compat::AttachmentStore> attachments,
                                   std::filesystem::path dsh_home)
    : catalog_bridge_(std::make_shared<CatalogBridge>()),
      transport_(std::move(transport)),
      credentials_(std::move(credentials)),
      account_(std::move(account)),
      attachments_(std::move(attachments)),
      dsh_home_(std::move(dsh_home)) {
  catalog_bridge_->owner = this;
  if (!account_ && transport_ && credentials_) {
    account_ = std::make_shared<account::DeepSeekAccountService>(transport_, credentials_);
  }
  if (!dsh_home_.empty() && transport_) {
    files_service_ = std::make_shared<DsFilesService>(dsh_home_, transport_);
    models_catalog_ = std::make_shared<DsModelsCatalog>(dsh_home_, transport_);
  }

  auto ds_models = defaultDeepSeekModels();
  if (models_catalog_) {
    if (auto cached = models_catalog_->loadCached("https://api.deepseek.com/anthropic")) {
      ds_models = std::move(*cached);
    }
  }
  auto bridge = catalog_bridge_;
  auto on_catalog = [bridge](const std::vector<compat::ModelDefinition>& models) {
    std::scoped_lock lk(bridge->mu);
    if (bridge->owner) bridge->owner->updateDeepSeekCatalogModels(models);
  };

  // 对齐原版 llm-deepseek-account：账号优先计费路由（未登录时自动回退 DEEPSEEK_API_KEY）
  compat::ModelRouteProfile ds_acc;
  ds_acc.provider_id = "deepseek-account";
  ds_acc.display_name = "DeepSeek Account";
  ds_acc.protocol = "deepseek-messages";
  ds_acc.base_url = "https://api.deepseek.com/anthropic";
  ds_acc.api_key_env = "DEEPSEEK_API_KEY";
  ds_acc.thinking_format = "deepseek";
  ds_acc.models = ds_models;
  registerProvider(std::make_shared<HttpLlmProvider>(
      ds_acc, transport_, credentials_, account_, DeepSeekAuthOrder::PreferAccountThenApiKey, RetryPolicy{},
      attachments_, dsh_home_, files_service_, models_catalog_, on_catalog));

  // 对齐原版 llm-deepseek：官方默认走 Anthropic Messages 兼容协议（https://api.deepseek.com/anthropic）
  compat::ModelRouteProfile ds;
  ds.provider_id = "deepseek-official";
  ds.display_name = "DeepSeek";
  ds.protocol = "deepseek-messages";
  ds.base_url = "https://api.deepseek.com/anthropic";
  ds.api_key_env = "DEEPSEEK_API_KEY";
  ds.thinking_format = "deepseek";
  ds.models = std::move(ds_models);
  registerProvider(std::make_shared<HttpLlmProvider>(
      ds, transport_, credentials_, account_, DeepSeekAuthOrder::PreferApiKeyThenAccount, RetryPolicy{},
      attachments_, dsh_home_, files_service_, models_catalog_, on_catalog));
}

ProviderRegistry::~ProviderRegistry() {
  if (catalog_bridge_) {
    std::scoped_lock lk(catalog_bridge_->mu);
    catalog_bridge_->owner = nullptr;
  }
}

bool ProviderRegistry::hasAttachmentStore() const noexcept {
  std::shared_lock lk(mu_);
  return attachments_ != nullptr;
}

void ProviderRegistry::setAttachmentContext(std::shared_ptr<compat::AttachmentStore> attachments,
                                            std::filesystem::path dsh_home) {
  std::shared_ptr<DsModelsCatalog> cat_copy;
  {
    std::unique_lock lk(mu_);
    attachments_ = std::move(attachments);
    dsh_home_ = std::move(dsh_home);
    if (!dsh_home_.empty() && transport_) {
      files_service_ = std::make_shared<DsFilesService>(dsh_home_, transport_);
      models_catalog_ = std::make_shared<DsModelsCatalog>(dsh_home_, transport_);
    }
    cat_copy = models_catalog_;
    for (auto& [pid, prov] : providers_) {
      if (auto* http_prov = dynamic_cast<HttpLlmProvider*>(prov.get())) {
        const bool is_ds = (pid == "deepseek-account" || pid == "deepseek-official");
        http_prov->setAttachmentContext(
            attachments_, dsh_home_, is_ds ? files_service_ : nullptr, is_ds ? models_catalog_ : nullptr);
      }
    }
  }
  if (cat_copy && !deepseek_models_overridden_.load(std::memory_order_acquire)) {
    if (auto cached = cat_copy->loadCached("https://api.deepseek.com/anthropic")) {
      updateDeepSeekCatalogModels(*cached);
    }
  }
}

void ProviderRegistry::setOnCatalogUpdated(std::function<void()> cb) {
  std::unique_lock lk(mu_);
  on_catalog_updated_ = std::move(cb);
}

void ProviderRegistry::updateDeepSeekCatalogModels(const std::vector<compat::ModelDefinition>& models) {
  if (models.empty()) return;
  std::function<void()> notify_cb;
  {
    std::shared_lock lk(mu_);
    if (deepseek_models_overridden_.load(std::memory_order_acquire)) return;
    for (std::string_view pid : {"deepseek-account", "deepseek-official"}) {
      auto it = providers_.find(std::string(pid));
      if (it != providers_.end()) {
        if (auto* http_prov = dynamic_cast<HttpLlmProvider*>(it->second.get())) {
          http_prov->setModels(models);
        }
      }
    }
    notify_cb = on_catalog_updated_;
  }
  if (notify_cb) notify_cb();
}

void ProviderRegistry::registerProvider(std::shared_ptr<ILlmProvider> provider, bool prioritize) {
  if (!provider) return;
  const std::string id = provider->info().id;
  std::unique_lock lk(mu_);
  providers_[id] = std::move(provider);
  auto it = std::find(provider_order_.begin(), provider_order_.end(), id);
  if (it != provider_order_.end()) provider_order_.erase(it);
  if (prioritize) {
    provider_order_.insert(provider_order_.begin(), id);
  } else {
    provider_order_.push_back(id);
  }
}

void ProviderRegistry::unregisterProvider(std::string_view provider_id) {
  std::unique_lock lk(mu_);
  const std::string key(provider_id);
  providers_.erase(key);
  provider_order_.erase(std::remove(provider_order_.begin(), provider_order_.end(), key),
                        provider_order_.end());
}

void ProviderRegistry::loadFromConfig(const compat::NativeUiConfig& cfg) {
  const std::string ds_url =
      cfg.deepseek_base_url.empty() ? "https://api.deepseek.com/anthropic" : cfg.deepseek_base_url;
  // rc.4：目录模型列表为空数组等同省略继承；兼容层会把显式 [] 标成 overridden，这里归一为 effective 语义。
  const bool deepseek_models_explicit = cfg.deepseek_models_overridden && !cfg.deepseek_models.empty();
  deepseek_models_overridden_.store(deepseek_models_explicit, std::memory_order_release);
  std::shared_ptr<compat::AttachmentStore> cur_att;
  std::filesystem::path cur_home;
  std::shared_ptr<DsFilesService> cur_files;
  std::shared_ptr<DsModelsCatalog> cur_cat;
  {
    std::shared_lock lk(mu_);
    cur_att = attachments_;
    cur_home = dsh_home_;
    cur_files = files_service_;
    cur_cat = models_catalog_;
  }
  auto ds_models = deepseek_models_explicit ? cfg.deepseek_models : defaultDeepSeekModels();
  if (!deepseek_models_explicit && cur_cat) {
    if (auto cached = cur_cat->loadCached(ds_url)) {
      ds_models = std::move(*cached);
    }
  }
  const auto ds_retry = RetryPolicy::fromConfig(cfg.deepseek_retry_policy);
  auto bridge = catalog_bridge_;
  auto on_catalog = [bridge](const std::vector<compat::ModelDefinition>& models) {
    std::scoped_lock lk(bridge->mu);
    if (bridge->owner) bridge->owner->updateDeepSeekCatalogModels(models);
  };

  {
    compat::ModelRouteProfile ds_acc;
    ds_acc.provider_id = "deepseek-account";
    ds_acc.display_name = "DeepSeek Account";
    ds_acc.protocol = "deepseek-messages";
    ds_acc.base_url = ds_url;
    ds_acc.api_key_env = "DEEPSEEK_API_KEY";
    ds_acc.thinking_format = "deepseek";
    ds_acc.models_overridden = deepseek_models_explicit;
    ds_acc.models = ds_models;
    registerProvider(std::make_shared<HttpLlmProvider>(
        ds_acc, transport_, credentials_, account_, DeepSeekAuthOrder::PreferAccountThenApiKey, ds_retry,
        cur_att, cur_home, cur_files, cur_cat, on_catalog));
  }

  {
    compat::ModelRouteProfile ds;
    ds.provider_id = "deepseek-official";
    ds.display_name = "DeepSeek";
    ds.protocol = "deepseek-messages";
    ds.base_url = ds_url;
    ds.api_key_env = "DEEPSEEK_API_KEY";
    ds.thinking_format = "deepseek";
    ds.models_overridden = deepseek_models_explicit;
    ds.models = ds_models;
    registerProvider(std::make_shared<HttpLlmProvider>(
        ds, transport_, credentials_, account_, DeepSeekAuthOrder::PreferApiKeyThenAccount, ds_retry,
        cur_att, cur_home, cur_files, cur_cat, on_catalog));
  }

  for (auto it = cfg.custom_providers.rbegin(); it != cfg.custom_providers.rend(); ++it) {
    compat::ModelRouteProfile prof = *it;
    const CatalogProviderSpec* spec = findBuiltinProviderSpec(prof.provider_id);
    if (spec != nullptr) {
      prof.is_catalog = true;
      // rc.4 目录路由：凭据引用未写时用该提供商的首选环境变量；未写 models 时展开已安装目录的模型与能力。
      if (prof.api_key_env.empty() && !spec->credential_envs.empty()) prof.api_key_env = spec->credential_envs.front();
      if (prof.display_name.empty()) prof.display_name = spec->display_name;
      // rc.4：目录路由 models: [] 等同省略并继承目录；兼容层会把显式空数组标成 models_overridden，这里归一。
      if (prof.models.empty()) prof.models_overridden = false;
      if (prof.models.empty() && !prof.models_overridden) {
        prof.models.reserve(spec->models.size());
        for (const auto& cm : spec->models) prof.models.push_back(builtinModelToDefinition(cm));
      }
      // 目录里本构建未实现协议的模型不得进入可选列表（bedrock/vertex/mistral/interactions/codex/radius 等）。
      // 路由显式声明 api 时全路由共用该协议（按覆盖协议判定）；否则逐模型按目录协议过滤。
      if (prof.api_explicit && !prof.protocol.empty()) {
        if (!isSupportedCatalogProtocol(prof.protocol)) prof.models.clear();
      } else {
        std::erase_if(prof.models, [&](const compat::ModelDefinition& def) {
          const CatalogModelSpec* cm = findBuiltinModelSpec(*spec, def.id);
          if (cm == nullptr) return false;
          const std::string& protocol = !cm->protocol.empty() ? cm->protocol : prof.protocol;
          return !isSupportedCatalogProtocol(protocol);
        });
      }
      // rc.4 modelOverrides：仅对目录路由且未显式替换 models 列表时生效（原版拒绝 models 与 modelOverrides 并存）。
      if (!prof.models_overridden && !prof.model_overrides.empty()) {
        for (const auto& [model_id, ov] : prof.model_overrides) {
          for (auto& def : prof.models) {
            if (def.id != model_id) continue;
            if (!ov.name.empty()) def.name = ov.name;
            if (ov.context_window > 0) def.context_window = ov.context_window;
            if (ov.max_tokens > 0) def.max_tokens = ov.max_tokens;
            if (!ov.input_modalities.empty()) def.input_modalities = ov.input_modalities;
            if (ov.disable_reasoning) {
              def.reasoning_efforts_specified = true;
              def.has_reasoning_efforts = false;
              def.reasoning_efforts.clear();
            } else if (ov.reasoning_efforts_specified) {
              def.reasoning_efforts_specified = true;
              def.has_reasoning_efforts = !ov.reasoning_efforts.empty();
              def.reasoning_efforts = ov.reasoning_efforts;
            }
            break;
          }
        }
      }
    }
    registerProvider(std::make_shared<HttpLlmProvider>(
                         prof, transport_, credentials_, nullptr, DeepSeekAuthOrder::ApiKeyOnly,
                         RetryPolicy::fromConfig(prof.retry_policy), cur_att, cur_home),
                     /*prioritize=*/true);
  }
}

std::shared_ptr<ILlmProvider> ProviderRegistry::find(std::string_view provider_id) const {
  std::shared_lock lk(mu_);
  auto it = providers_.find(std::string(provider_id));
  return it == providers_.end() ? nullptr : it->second;
}

std::vector<ProviderInfo> ProviderRegistry::listProviders() const {
  std::shared_lock lk(mu_);
  std::vector<ProviderInfo> out;
  out.reserve(provider_order_.size());
  for (const auto& id : provider_order_) {
    auto it = providers_.find(id);
    if (it != providers_.end()) {
      out.push_back(it->second->info());
    }
  }
  return out;
}

std::optional<compat::ModelDefinition> ProviderRegistry::findModelDefinition(
    std::string_view provider_id, std::string_view model_id) const {
  auto prov = find(provider_id);
  if (!prov) return std::nullopt;
  const auto pi = prov->info();
  for (const auto& m : pi.models) {
    if (m.id == model_id) return m;
  }
  return std::nullopt;
}

bool ProviderRegistry::routeUsesAccountBilling(std::string_view provider_id) const {
  if (!account_) return false;
  auto tok = account_->resolveAccountToken();
  if (!tok || !tok.value().has_value() || tok.value()->empty()) return false;
  if (provider_id == "deepseek-account") return true;
  if (provider_id == "deepseek-official") {
    if (!credentials_) return true;
    auto key = credentials_->resolve("DEEPSEEK_API_KEY");
    return !key || !key.value().has_value() || key.value()->secret.empty();
  }
  return false;
}

}  // namespace dsh::llm
