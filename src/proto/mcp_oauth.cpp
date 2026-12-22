#include "proto/mcp_oauth.h"

#include "base/crypto.h"
#include "base/time_utils.h"
#include "net/url.h"

#include <cctype>
#include <iomanip>
#include <limits>
#include <sstream>

namespace dsh::proto {

namespace {

constexpr int64_t kRefreshSkewMs = 60'000;

std::string toLowerAscii(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

std::string jsonStringOr(const nlohmann::json& obj, const char* key, std::string fallback = {}) {
  if (obj.is_object() && obj.contains(key) && obj[key].is_string()) {
    return obj[key].get<std::string>();
  }
  return fallback;
}

std::string formatHostForUrl(std::string_view raw_host) {
  std::string host = toLowerAscii(raw_host);
  if (host.find(':') != std::string::npos && !host.starts_with('[')) {
    return "[" + host + "]";
  }
  return host;
}

std::string originOfUrl(std::string_view raw_url) {
  auto parsed = net::parseHttpUrl(raw_url);
  if (!parsed) return {};
  const std::string scheme = toLowerAscii(parsed->scheme);
  std::string origin = scheme + "://" + formatHostForUrl(parsed->host);
  if ((scheme == "http" && parsed->port != 80) || (scheme == "https" && parsed->port != 443)) {
    origin += ":" + std::to_string(parsed->port);
  }
  return origin;
}

std::string cleanUrlPath(std::string_view path_and_query) {
  std::string path(path_and_query);
  if (const size_t q = path.find('?'); q != std::string::npos) path.resize(q);
  if (const size_t h = path.find('#'); h != std::string::npos) path.resize(h);
  while (path.size() > 1 && path.back() == '/') path.pop_back();
  return path;
}

// RFC 8414 §3 / RFC 9728 §3.1：带路径的端点需在路径之前插入 /.well-known/...
std::string buildWellKnownPathUrl(std::string_view base_url, std::string_view well_known_prefix) {
  auto parsed = net::parseHttpUrl(base_url);
  if (!parsed) return std::string(base_url) + std::string(well_known_prefix);
  const std::string origin = originOfUrl(base_url);
  const std::string path = cleanUrlPath(parsed->path_and_query);
  if (path.empty() || path == "/") {
    return origin + std::string(well_known_prefix);
  }
  return origin + std::string(well_known_prefix) + path;
}

int64_t readExpiresAtMs(const nlohmann::json& g) {
  return (g.contains("expiresAt") && g["expiresAt"].is_number())
             ? static_cast<int64_t>(g["expiresAt"].get<double>())
             : 0;
}

std::string readTokenEndpoint(const nlohmann::json& g) {
  return (g.contains("metadata") && g["metadata"].is_object())
             ? jsonStringOr(g["metadata"], "token_endpoint")
             : std::string{};
}

net::HttpRequest makeOAuthHttpRequest(std::string method, std::string url, int64_t timeout_ms = 15'000) {
  net::HttpRequest req;
  req.method = std::move(method);
  req.url = std::move(url);
  req.allow_redirects = false;
  req.forbid_https_downgrade = true;
  req.block_cloud_metadata = true;
  req.idle_timeout_ms = timeout_ms;
  req.total_timeout_ms = timeout_ms + 5'000;
  req.headers.emplace_back("Accept", "application/json");
  return req;
}

// 校验 Grant 记录与当前服务器配置（serverUrl / clientId / scopes / issuer）及伴随客户端记录绑定一致
bool validateGrantBinding(const compat::McpServerConfig& cfg,
                          const nlohmann::json& g,
                          const compat::CredentialStore* creds,
                          std::string* out_issuer = nullptr) {
  if (!g.is_object()) return false;
  if (g.contains("type") && g["type"].is_string() && g["type"].get<std::string>() != "mcp-oauth-grant") {
    return false;
  }
  const std::string norm_url = McpOAuthClient::normalizeServerUrl(cfg.url);
  const std::string rec_server_url = jsonStringOr(g, "serverUrl");
  if (rec_server_url.empty() || McpOAuthClient::normalizeServerUrl(rec_server_url) != norm_url) {
    return false;
  }
  const std::string rec_cfg_cid = jsonStringOr(g, "configuredClientId");
  if (rec_cfg_cid != cfg.oauth_client_id) {
    return false;
  }
  const std::string rec_cfg_scope = jsonStringOr(g, "configuredScope");
  if (rec_cfg_scope != McpOAuthClient::joinConfiguredScopes(cfg.oauth_scopes)) {
    return false;
  }
  const std::string grant_issuer = jsonStringOr(g, "issuer");
  if (grant_issuer.empty()) return false;
  if (g.contains("metadata") && g["metadata"].is_object()) {
    const std::string meta_issuer = jsonStringOr(g["metadata"], "issuer");
    if (!meta_issuer.empty() && meta_issuer != grant_issuer) return false;
  }
  const std::string grant_client_id = jsonStringOr(g, "clientId");
  if (grant_client_id.empty()) return false;
  if (!cfg.oauth_client_id.empty() && grant_client_id != cfg.oauth_client_id) {
    return false;
  }

  // 若 Grant 绑定了伴随客户端记录，校验记录格式、issuer 与 client_id 一致性（防篡改或跨 issuer 串用）
  const std::string client_key = jsonStringOr(g, "clientKey");
  if (!client_key.empty()) {
    if (!compat::CredentialStore::isValidRecordKey(client_key)) return false;
    if (creds != nullptr) {
      auto client_rec = creds->readGrantJsonRecord(client_key);
      if (client_rec && client_rec.value().has_value()) {
        const auto& cr = *client_rec.value();
        if (!cr.is_object() || jsonStringOr(cr, "type") != "mcp-oauth-client") return false;
        if (jsonStringOr(cr, "issuer") != grant_issuer) return false;
        if (!cr.contains("information") || !cr["information"].is_object()) return false;
        if (jsonStringOr(cr["information"], "client_id") != grant_client_id) return false;
      }
    }
  }

  if (!g.contains("tokens") || !g["tokens"].is_object()) return false;
  if (jsonStringOr(g["tokens"], "access_token").empty()) return false;
  if (out_issuer != nullptr) *out_issuer = grant_issuer;
  return true;
}

McpOAuthPassiveResult makeReasonResult(McpAuthorizationReason reason, std::string detail = {}) {
  McpOAuthPassiveResult r;
  r.reason = reason;
  r.error = detail.empty()
                ? ("MCP OAuth requires authorization: " + std::string(mcpAuthorizationReasonName(reason)))
                : std::move(detail);
  return r;
}

// 离开作用域自动擦除请求体与 Authorization 请求头中的敏感凭据
struct ScopedRequestWipe {
  net::HttpRequest* req = nullptr;
  ~ScopedRequestWipe() {
    if (!req) return;
    if (!req->body.empty()) {
      crypto::secureWipeMemory(req->body.data(), req->body.size());
      req->body.clear();
    }
    for (auto& [k, v] : req->headers) {
      if (!v.empty() && toLowerAscii(k) == "authorization") {
        crypto::secureWipeMemory(v.data(), v.size());
        v.clear();
      }
    }
  }
};

std::string resolveClientAuthMethod(const nlohmann::json& info_obj, std::string_view client_secret) {
  std::string method = toLowerAscii(jsonStringOr(info_obj, "token_endpoint_auth_method"));
  if (method.empty()) {
    return client_secret.empty() ? "none" : "client_secret_basic";
  }
  return method;
}

bool redirectUrisContain(const nlohmann::json& info_obj, std::string_view target_uri) {
  if (!info_obj.is_object() || !info_obj.contains("redirect_uris") || !info_obj["redirect_uris"].is_array()) {
    return false;
  }
  for (const auto& u : info_obj["redirect_uris"]) {
    if (u.is_string() && u.get_ref<const std::string&>() == target_uri) return true;
  }
  return false;
}

bool isClientSecretExpired(const nlohmann::json& info_obj) {
  if (!info_obj.is_object() || !info_obj.contains("client_secret_expires_at") ||
      !info_obj["client_secret_expires_at"].is_number_integer()) {
    return false;
  }
  const int64_t exp_sec = info_obj["client_secret_expires_at"].get<int64_t>();
  return exp_sec > 0 && (nowEpochMs() / 1000LL) >= exp_sec;
}

}  // namespace

std::string_view mcpAuthorizationReasonName(McpAuthorizationReason reason) noexcept {
  switch (reason) {
    case McpAuthorizationReason::Missing:  return "missing";
    case McpAuthorizationReason::Expired:  return "expired";
    case McpAuthorizationReason::Binding:  return "binding";
    case McpAuthorizationReason::Rejected: return "rejected";
    case McpAuthorizationReason::Scope:    return "scope";
  }
  return "missing";
}

McpOAuthClient::McpOAuthClient(compat::McpServerConfig cfg,
                               std::shared_ptr<net::IHttpTransport> http,
                               std::shared_ptr<compat::CredentialStore> creds)
    : cfg_(std::move(cfg)), http_(std::move(http)), creds_(std::move(creds)) {}

std::string McpOAuthClient::grantKeyFor(const compat::McpServerConfig& cfg) {
  if (!cfg.oauth_credential_key.empty()) return cfg.oauth_credential_key;
  return "mcp-client/" + compat::CredentialStore::normalizeCredentialKeySegment(cfg.name);
}

std::string McpOAuthClient::grantKey() const {
  return grantKeyFor(cfg_);
}

std::string McpOAuthClient::urlEncode(std::string_view s) {
  std::ostringstream oss;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      oss << static_cast<char>(c);
    } else {
      oss << '%' << std::uppercase << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(c);
    }
  }
  return oss.str();
}

std::string McpOAuthClient::joinConfiguredScopes(const std::vector<std::string>& scopes) {
  std::string out;
  for (size_t i = 0; i < scopes.size(); ++i) {
    if (i > 0) out.push_back(' ');
    out += scopes[i];
  }
  return out;
}

// expires_in 秒转绝对毫秒时间戳：按剩余 int64 上限钳制，避免加上 now 后溢出
int64_t expiresAtFromNowMs(int64_t expires_in_seconds) {
  const int64_t now = nowEpochMs();
  const int64_t max_seconds = (std::numeric_limits<int64_t>::max() - now) / 1000;
  return now + std::min(expires_in_seconds, max_seconds) * 1000;
}

int64_t McpOAuthClient::safeExpiresInSeconds(const nlohmann::json& j) {
  if (j.is_object() && j.contains("expires_in") && j["expires_in"].is_number_integer()) {
    const int64_t v = j["expires_in"].get<int64_t>();
    // 秒转毫秒时会乘 1000，先钳住上限避免 int64 溢出
    if (v > 0) return std::min<int64_t>(v, std::numeric_limits<int64_t>::max() / 1000);
  }
  return 0;
}

std::string McpOAuthClient::parseOAuthErrorCode(std::string_view response_body) {
  if (response_body.empty()) return {};
  try {
    auto j = nlohmann::json::parse(response_body);
    return toLowerAscii(jsonStringOr(j, "error"));
  } catch (...) {
    return {};
  }
}

bool McpOAuthClient::isAllowedOAuthUrl(std::string_view raw_url) {
  if (raw_url.empty()) return false;
  for (unsigned char c : raw_url) {
    if (c <= 0x20 || c == 0x7F || c == '\'' || c == '"') return false;
  }
  auto parsed = net::parseHttpUrl(raw_url);
  if (!parsed) return false;
  const std::string scheme = toLowerAscii(parsed->scheme);
  if (scheme == "https") return true;
  if (scheme == "http") {
    const std::string host = toLowerAscii(parsed->host);
    return host == "127.0.0.1" || host == "localhost" || host == "::1";
  }
  return false;
}

std::string McpOAuthClient::normalizeServerUrl(std::string_view raw) {
  auto parsed = net::parseHttpUrl(raw);
  if (!parsed) return std::string(raw);
  const std::string scheme = toLowerAscii(parsed->scheme);
  std::string out = scheme + "://" + formatHostForUrl(parsed->host);
  const bool default_port = (scheme == "http" && parsed->port == 80) || (scheme == "https" && parsed->port == 443);
  if (!default_port && parsed->port != 0) {
    out += ":" + std::to_string(parsed->port);
  }
  const std::string& pq = parsed->path_and_query;
  if (pq.empty()) {
    out.push_back('/');
  } else if (pq.front() == '?') {
    out.push_back('/');
    out += pq;
  } else {
    if (pq.front() != '/') out.push_back('/');
    out += pq;
  }
  if (const size_t hash_pos = raw.find('#'); hash_pos != std::string_view::npos) {
    out.append(raw.substr(hash_pos));
  }
  return out;
}

std::string McpOAuthClient::extractWwwAuthenticateParam(std::string_view header, std::string_view key) {
  auto lowerCh = [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };
  for (size_t i = 0; i + key.size() + 1 < header.size(); ++i) {
    if (i > 0) {
      const char prev = header[i - 1];
      if (std::isalnum(static_cast<unsigned char>(prev)) || prev == '_' || prev == '-') continue;
    }
    bool match = true;
    for (size_t j = 0; j < key.size(); ++j) {
      if (lowerCh(header[i + j]) != lowerCh(key[j])) {
        match = false;
        break;
      }
    }
    if (!match || header[i + key.size()] != '=') continue;
    const size_t val_pos = i + key.size() + 1;
    if (val_pos >= header.size()) return {};
    if (header[val_pos] == '"') {
      const size_t end = header.find('"', val_pos + 1);
      if (end == std::string_view::npos) return {};
      return std::string(header.substr(val_pos + 1, end - val_pos - 1));
    }
    size_t end = val_pos;
    while (end < header.size() && header[end] != ',' && header[end] != ' ' && header[end] != '\t') ++end;
    return std::string(header.substr(val_pos, end - val_pos));
  }
  return {};
}

bool McpOAuthClient::isInsufficientScopeChallenge(std::string_view www_authenticate) {
  return toLowerAscii(extractWwwAuthenticateParam(www_authenticate, "error")) == "insufficient_scope";
}

void McpOAuthClient::applyTokenEndpointClientAuth(const McpOAuthClientInfo& client,
                                                  net::HttpRequest& req,
                                                  std::string& form_body) {
  const std::string method = toLowerAscii(client.token_endpoint_auth_method);
  if (!client.client_secret.empty() && method != "none") {
    if (method == "client_secret_post") {
      if (!client.client_id.empty()) form_body += "&client_id=" + urlEncode(client.client_id);
      form_body += "&client_secret=" + urlEncode(client.client_secret);
      return;
    }
    // 默认按 RFC 6749 §2.3.1 使用 client_secret_basic：HTTP Basic Authorization 头
    std::string raw = urlEncode(client.client_id) + ":" + urlEncode(client.client_secret);
    std::string b64 = crypto::toBase64(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(raw.data()), raw.size()));
    crypto::secureWipeMemory(raw.data(), raw.size());
    req.headers.emplace_back("Authorization", "Basic " + b64);
    crypto::secureWipeMemory(b64.data(), b64.size());
    return;
  }
  if (!client.client_id.empty()) {
    form_body += "&client_id=" + urlEncode(client.client_id);
  }
}

McpOAuthGrantInspection McpOAuthClient::inspectGrantStatus(const compat::McpServerConfig& cfg,
                                                           const compat::CredentialStore& creds) {
  McpOAuthGrantInspection info;
  info.grant_key = grantKeyFor(cfg);
  auto rec = creds.readGrantJsonRecord(info.grant_key);
  if (!rec || !rec.value().has_value()) {
    info.reason = McpAuthorizationReason::Missing;
    return info;
  }
  info.has_grant = true;
  const auto& g = *rec.value();
  if (!validateGrantBinding(cfg, g, &creds, &info.issuer)) {
    info.reason = McpAuthorizationReason::Binding;
    return info;
  }
  const auto& tokens = g["tokens"];
  info.has_refresh_token = !jsonStringOr(tokens, "refresh_token").empty();
  info.expires_at_ms = readExpiresAtMs(g);
  info.expired = (info.expires_at_ms > 0 && nowEpochMs() + kRefreshSkewMs >= info.expires_at_ms);
  if (info.expired && !info.has_refresh_token) {
    info.reason = McpAuthorizationReason::Expired;
    info.usable = false;
    return info;
  }
  info.usable = true;
  return info;
}

McpOAuthGrantInspection McpOAuthClient::inspectGrantStatus() const {
  if (!creds_) {
    McpOAuthGrantInspection info;
    info.grant_key = grantKey();
    info.reason = McpAuthorizationReason::Missing;
    return info;
  }
  return inspectGrantStatus(cfg_, *creds_);
}

Result<void> McpOAuthClient::clearGrantOnly(const std::shared_ptr<compat::CredentialStore>& creds,
                                            std::string_view key) {
  if (!creds) {
    return Error::make(ErrorDomain::Credential, "MCP_CREDENTIALS_UNAVAILABLE",
                       "Credential store is unavailable");
  }
  // 严格仅删除 Grant 记录，保留伴随动态客户端注册记录，不向远端发 revoke
  return creds->deleteRecord(key);
}

Result<void> McpOAuthClient::clearGrantOnly() {
  return clearGrantOnly(creds_, grantKey());
}

std::string McpOAuthClient::computeClientKey(std::string_view server_url,
                                             std::string_view issuer,
                                             std::string_view redirect_uri) const {
  const std::string cfg_scope = joinConfiguredScopes(cfg_.oauth_scopes);
  nlohmann::json key_tuple = nlohmann::json::array({
      std::string(server_url),
      std::string(issuer),
      std::string(redirect_uri),
      cfg_.oauth_client_id.empty() ? nlohmann::json(nullptr) : nlohmann::json(cfg_.oauth_client_id),
      cfg_scope.empty() ? nlohmann::json(nullptr) : nlohmann::json(cfg_scope),
  });
  return grantKey() + "-client-" + crypto::sha256Hex(key_tuple.dump());
}

McpOAuthPassiveResult McpOAuthClient::resolveAccessTokenPassive(std::stop_token stop) {
  if (stop.stop_requested()) {
    McpOAuthPassiveResult r;
    r.error = "OAuth token resolution cancelled";
    return r;
  }
  if (!creds_) {
    return makeReasonResult(McpAuthorizationReason::Missing, "Credential store unavailable");
  }
  const std::string key = grantKey();
  auto rec = creds_->readGrantJsonRecord(key);
  if (!rec) {
    McpOAuthPassiveResult r;
    r.error = rec.error().message;
    return r;
  }
  if (!rec.value().has_value()) {
    return makeReasonResult(McpAuthorizationReason::Missing);
  }

  const auto& g = *rec.value();
  if (!validateGrantBinding(cfg_, g, creds_.get())) {
    return makeReasonResult(McpAuthorizationReason::Binding);
  }
  const auto& tokens = g["tokens"];
  const std::string access_token = jsonStringOr(tokens, "access_token");
  const std::string grant_id = jsonStringOr(g, "id");
  const int64_t expires_at = readExpiresAtMs(g);
  if (expires_at == 0 || nowEpochMs() + kRefreshSkewMs < expires_at) {
    McpOAuthPassiveResult ok;
    ok.access_token = access_token;
    ok.grant_id = grant_id;
    return ok;
  }

  const std::string refresh_token = jsonStringOr(tokens, "refresh_token");
  if (refresh_token.empty()) {
    return makeReasonResult(McpAuthorizationReason::Expired);
  }

  std::string token_endpoint = readTokenEndpoint(g);
  if (token_endpoint.empty()) {
    if (auto dm = discoverMetadata({}, stop)) token_endpoint = dm->token_endpoint;
  }
  return refreshLocked(grant_id, access_token, token_endpoint, /*force_refresh=*/false, stop);
}

McpOAuthPassiveResult McpOAuthClient::refreshOnUnauthorizedPassive(std::string_view rejected_access_token,
                                                                   std::string_view www_authenticate,
                                                                   std::stop_token stop) {
  if (stop.stop_requested()) return {{}, {}, std::nullopt, "OAuth refresh cancelled"};
  if (isInsufficientScopeChallenge(www_authenticate)) {
    return makeReasonResult(McpAuthorizationReason::Scope);
  }
  if (!creds_) return makeReasonResult(McpAuthorizationReason::Rejected);
  auto rec = creds_->readGrantJsonRecord(grantKey());
  if (!rec || !rec.value().has_value()) return makeReasonResult(McpAuthorizationReason::Missing);
  const auto& g = *rec.value();
  if (!validateGrantBinding(cfg_, g, creds_.get())) {
    return makeReasonResult(McpAuthorizationReason::Binding);
  }
  std::string token_endpoint = readTokenEndpoint(g);
  if (token_endpoint.empty()) {
    if (auto dm = discoverMetadata(www_authenticate, stop)) token_endpoint = dm->token_endpoint;
  }
  return refreshLocked(jsonStringOr(g, "id"), rejected_access_token, token_endpoint,
                       /*force_refresh=*/true, stop);
}

McpOAuthPassiveResult McpOAuthClient::refreshLocked(std::string_view expected_grant_id,
                                                    std::string_view stale_access_token,
                                                    std::string_view discovered_token_endpoint,
                                                    bool force_refresh,
                                                    std::stop_token stop) {
  if (!creds_) return makeReasonResult(McpAuthorizationReason::Missing);
  if (!http_) {
    McpOAuthPassiveResult r;
    r.error = "HTTP transport unavailable";
    return r;
  }

  McpOAuthPassiveResult outcome;
  std::string invalidate_client_key;
  const std::string key = grantKey();
  const auto mod_res = creds_->modifyGrantJsonRecord(
      key,
      [&](const std::optional<nlohmann::json>& current) -> Result<std::optional<nlohmann::json>> {
        if (stop.stop_requested()) {
          return Error::make(ErrorDomain::Cancelled, "MCP_CANCELLED", "OAuth refresh cancelled");
        }
        if (!current.has_value()) {
          outcome = makeReasonResult(McpAuthorizationReason::Missing);
          return current;
        }
        const auto& g = *current;
        // 锁内仅做纯内存校验，避免在持有 30s 文件锁期间再次写入凭据文件
        if (!validateGrantBinding(cfg_, g, nullptr)) {
          outcome = makeReasonResult(McpAuthorizationReason::Binding);
          return current;
        }
        const std::string cur_grant_id = jsonStringOr(g, "id");
        if (!expected_grant_id.empty() && !cur_grant_id.empty() && cur_grant_id != expected_grant_id) {
          outcome = makeReasonResult(McpAuthorizationReason::Binding);
          return current;
        }

        const auto& cur_tokens = g["tokens"];
        const std::string cur_at = jsonStringOr(cur_tokens, "access_token");
        const int64_t cur_exp = readExpiresAtMs(g);
        const bool cur_fresh = (cur_exp == 0 || nowEpochMs() + kRefreshSkewMs < cur_exp);
        // Double-check：若其他进程/线程已在我们等锁期间刷新并落盘了新令牌，直接复用且零写盘
        if (cur_at != stale_access_token && (force_refresh || cur_fresh)) {
          outcome.access_token = cur_at;
          outcome.grant_id = cur_grant_id;
          return current;
        }

        const std::string refresh_token = jsonStringOr(cur_tokens, "refresh_token");
        if (refresh_token.empty()) {
          outcome = makeReasonResult(force_refresh ? McpAuthorizationReason::Rejected
                                                   : McpAuthorizationReason::Expired);
          return current;
        }

        std::string token_ep = readTokenEndpoint(g);
        if (token_ep.empty()) token_ep = std::string(discovered_token_endpoint);
        if (!isAllowedOAuthUrl(token_ep)) {
          outcome.error = "OAuth token_endpoint is missing or unsafe";
          return current;
        }

        // 读取伴随动态客户端记录以还原 client_secret 与 token_endpoint_auth_method
        McpOAuthClientInfo client_info;
        client_info.client_id = jsonStringOr(g, "clientId", cfg_.oauth_client_id);
        client_info.client_key = jsonStringOr(g, "clientKey");
        const std::string grant_issuer = jsonStringOr(g, "issuer");
        struct ClientWipeGuard {
          McpOAuthClientInfo* info;
          ~ClientWipeGuard() { info->wipeSecrets(); }
        } client_wiper{&client_info};
        if (!client_info.client_key.empty() && compat::CredentialStore::isValidRecordKey(client_info.client_key)) {
          if (auto crec = creds_->readGrantJsonRecord(client_info.client_key);
              crec && crec.value().has_value() && crec.value()->is_object()) {
            const auto& cr = *crec.value();
            if (jsonStringOr(cr, "type") == "mcp-oauth-client" &&
                jsonStringOr(cr, "issuer") == grant_issuer &&
                cr.contains("information") && cr["information"].is_object() &&
                jsonStringOr(cr["information"], "client_id") == client_info.client_id) {
              client_info.client_secret = jsonStringOr(cr["information"], "client_secret");
              client_info.token_endpoint_auth_method =
                  resolveClientAuthMethod(cr["information"], client_info.client_secret);
            }
          }
        }

        const std::string resource = jsonStringOr(g, "resource", normalizeServerUrl(cfg_.url));
        std::string form = "grant_type=refresh_token&refresh_token=" + urlEncode(refresh_token);
        if (!resource.empty()) form += "&resource=" + urlEncode(resource);

        net::HttpRequest req = makeOAuthHttpRequest("POST", token_ep);
        applyTokenEndpointClientAuth(client_info, req, form);
        req.body = std::move(form);
        req.headers.emplace_back("Content-Type", "application/x-www-form-urlencoded");
        ScopedRequestWipe wipe_req{&req};

        auto http_res = http_->sendBuffered(req, stop, 256u * 1024u);
        if (!http_res) {
          if (http_res.error().domain == ErrorDomain::Cancelled) return http_res.error();
          outcome.error = "MCP OAuth token refresh request failed";
          return current;
        }
        const int status = http_res.value().first.status_code;
        const std::string& body = http_res.value().second;
        if (status < 200 || status >= 300) {
          const std::string err_code = parseOAuthErrorCode(body);
          if (err_code == "invalid_client") {
            invalidate_client_key = client_info.client_key;
          }
          if (err_code == "invalid_grant" || err_code == "invalid_client" ||
              err_code == "unauthorized_client" || status == 401) {
            outcome = makeReasonResult(McpAuthorizationReason::Rejected);
          } else if (err_code == "insufficient_scope") {
            outcome = makeReasonResult(McpAuthorizationReason::Scope);
          } else {
            outcome.error = "MCP OAuth token refresh returned HTTP " + std::to_string(status);
          }
          return current;
        }

        nlohmann::json tok_json;
        try {
          tok_json = nlohmann::json::parse(body);
        } catch (...) {
          outcome.error = "MCP OAuth token refresh returned invalid JSON";
          return current;
        }
        const std::string new_at = jsonStringOr(tok_json, "access_token");
        if (new_at.empty()) {
          outcome.error = "MCP OAuth token refresh missing access_token";
          return current;
        }
        const std::string next_rt = jsonStringOr(tok_json, "refresh_token", refresh_token);
        const int64_t expires_in = safeExpiresInSeconds(tok_json);

        nlohmann::json updated = g;
        nlohmann::json merged_tokens = cur_tokens;
        merged_tokens["access_token"] = new_at;
        merged_tokens["token_type"] =
            jsonStringOr(tok_json, "token_type", jsonStringOr(cur_tokens, "token_type", "Bearer"));
        if (!next_rt.empty()) merged_tokens["refresh_token"] = next_rt;
        if (tok_json.contains("scope") && tok_json["scope"].is_string()) {
          merged_tokens["scope"] = tok_json["scope"];
        }
        if (tok_json.contains("id_token") && tok_json["id_token"].is_string()) {
          merged_tokens["id_token"] = tok_json["id_token"];
        }
        updated["tokens"] = std::move(merged_tokens);
        if (expires_in > 0) {
          updated["expiresAt"] = expiresAtFromNowMs(expires_in);
        } else {
          updated.erase("expiresAt");
        }
        outcome.access_token = new_at;
        outcome.grant_id = cur_grant_id;
        return std::optional<nlohmann::json>(std::move(updated));
      });

  if (!mod_res) {
    McpOAuthPassiveResult err;
    err.error = mod_res.error().message;
    return err;
  }
  // 释放 Grant 写锁后再清理失效动态客户端缓存，避免同线程重入文件锁
  if (!invalidate_client_key.empty()) {
    (void)invalidateDynamicClient(invalidate_client_key);
  }
  return outcome;
}

std::string McpOAuthClient::loadCachedAccessToken(std::stop_token stop) {
  auto res = resolveAccessTokenPassive(stop);
  return res.ok() ? std::move(res.access_token) : std::string{};
}

Result<McpOAuthMetadata> McpOAuthClient::discoverMetadata(std::string_view www_authenticate,
                                                          std::stop_token stop) {
  if (!http_) return Error::make(ErrorDomain::Mcp, "MCP_OAUTH_NO_HTTP", "HTTP transport unavailable");
  const std::string origin = originOfUrl(cfg_.url);
  if (origin.empty() || !isAllowedOAuthUrl(cfg_.url)) {
    return Error::make(ErrorDomain::Mcp, "MCP_OAUTH_BAD_URL", "Invalid or unsafe MCP server URL for OAuth");
  }

  auto fetchJson = [&](const std::string& url) -> std::optional<nlohmann::json> {
    if (!isAllowedOAuthUrl(url)) return std::nullopt;
    net::HttpRequest req = makeOAuthHttpRequest("GET", url, 15'000);
    auto res = http_->sendBuffered(req, stop, 512u * 1024u);
    if (!res || res.value().first.status_code < 200 || res.value().first.status_code >= 300) {
      return std::nullopt;
    }
    try {
      auto j = nlohmann::json::parse(res.value().second);
      return j.is_object() ? std::optional<nlohmann::json>(std::move(j)) : std::nullopt;
    } catch (...) {
      return std::nullopt;
    }
  };

  // 1) RFC 9728 §3.1 路径优先发现：
  //    ① 401 WWW-Authenticate 中的 resource_metadata
  //    ② origin/.well-known/oauth-protected-resource<path>（覆盖腾讯文档 https://docs.qq.com/openapi/mcp 等带路径端点）
  //    ③ origin/.well-known/oauth-protected-resource（根路径回退）
  std::vector<std::string> prm_candidates;
  if (const std::string header_rm = extractWwwAuthenticateParam(www_authenticate, "resource_metadata");
      !header_rm.empty()) {
    prm_candidates.push_back(header_rm);
  }
  const std::string path_prm = buildWellKnownPathUrl(cfg_.url, "/.well-known/oauth-protected-resource");
  const std::string root_prm = origin + "/.well-known/oauth-protected-resource";
  auto pushUnique = [&](const std::string& u) {
    if (!u.empty() && std::find(prm_candidates.begin(), prm_candidates.end(), u) == prm_candidates.end()) {
      prm_candidates.push_back(u);
    }
  };
  pushUnique(path_prm);
  pushUnique(root_prm);

  std::string auth_server_base = origin;
  std::string discovered_resource = normalizeServerUrl(cfg_.url);
  for (const auto& candidate_url : prm_candidates) {
    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "MCP_CANCELLED", "OAuth discovery cancelled");
    }
    if (auto prm = fetchJson(candidate_url); prm.has_value()) {
      if (prm->contains("authorization_servers") && (*prm)["authorization_servers"].is_array() &&
          !(*prm)["authorization_servers"].empty() && (*prm)["authorization_servers"][0].is_string()) {
        auth_server_base = (*prm)["authorization_servers"][0].get<std::string>();
        while (auth_server_base.size() > 1 && auth_server_base.back() == '/') {
          auth_server_base.pop_back();
        }
      }
      // RFC 9728：PRM 的 resource 必填且须为合法 URL 并等于本服务 URL，不能借合法授权服务器取他方令牌
      const std::string r = jsonStringOr(*prm, "resource");
      if (r.empty() || !isAllowedOAuthUrl(r) || normalizeServerUrl(r) != normalizeServerUrl(cfg_.url)) {
        return Error::make(ErrorDomain::Mcp, "MCP_OAUTH_INCOMPLETE_META",
                           "OAuth protected resource metadata missing resource or does not match the server URL");
      }
      discovered_resource = normalizeServerUrl(r);
      break;
    }
  }

  // 2) RFC 8414 / OIDC 授权服务器元数据发现：先路径插入，再 OIDC Discovery 1.0 §4 路径追加回退
  const std::string rfc8414_url = buildWellKnownPathUrl(auth_server_base, "/.well-known/oauth-authorization-server");
  const std::string oidc_insert_url = buildWellKnownPathUrl(auth_server_base, "/.well-known/openid-configuration");
  const std::string oidc_append_url = auth_server_base + "/.well-known/openid-configuration";
  auto as_meta = fetchJson(rfc8414_url);
  if (!as_meta.has_value() && !stop.stop_requested()) {
    as_meta = fetchJson(oidc_insert_url);
  }
  if (!as_meta.has_value() && !stop.stop_requested() && oidc_append_url != oidc_insert_url) {
    as_meta = fetchJson(oidc_append_url);
  }
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "MCP_CANCELLED", "OAuth discovery cancelled");
  }
  if (!as_meta.has_value()) {
    return Error::make(ErrorDomain::Mcp, "MCP_OAUTH_DISCOVERY_FAILED",
                       "Failed to discover OAuth authorization server metadata");
  }

  // RFC 8414 §3.3：issuer 必填且必须与发现该元数据的授权服务器 URL 一致
  const std::string issuer_value = jsonStringOr(*as_meta, "issuer");
  if (issuer_value.empty() || normalizeServerUrl(issuer_value) != normalizeServerUrl(auth_server_base)) {
    return Error::make(ErrorDomain::Mcp, "MCP_OAUTH_INCOMPLETE_META",
                       "OAuth metadata issuer is missing or does not match the authorization server URL");
  }
  McpOAuthMetadata meta;
  meta.issuer = issuer_value;
  meta.authorization_endpoint = jsonStringOr(*as_meta, "authorization_endpoint");
  meta.token_endpoint = jsonStringOr(*as_meta, "token_endpoint");
  meta.registration_endpoint = jsonStringOr(*as_meta, "registration_endpoint");
  meta.resource_uri = std::move(discovered_resource);
  meta.challenge_scope = extractWwwAuthenticateParam(www_authenticate, "scope");
  if (as_meta->contains("authorization_response_iss_parameter_supported") &&
      (*as_meta)["authorization_response_iss_parameter_supported"].is_boolean()) {
    meta.authorization_response_iss_parameter_supported =
        (*as_meta)["authorization_response_iss_parameter_supported"].get<bool>();
  }

  if (!isAllowedOAuthUrl(meta.authorization_endpoint) || !isAllowedOAuthUrl(meta.token_endpoint)) {
    return Error::make(ErrorDomain::Mcp, "MCP_OAUTH_INCOMPLETE_META",
                       "OAuth metadata missing or unsafe authorization_endpoint/token_endpoint");
  }
  return meta;
}

Result<McpOAuthClientInfo> McpOAuthClient::ensureClientInfo(const McpOAuthMetadata& meta,
                                                            const std::string& redirect_uri,
                                                            std::stop_token stop,
                                                            bool force_reregister) {
  const std::string server_url = normalizeServerUrl(cfg_.url);
  const std::string issuer = !meta.issuer.empty() ? meta.issuer : originOfUrl(meta.token_endpoint);
  // 使用完整 redirect_uri（含临时回环端口）计算 client_key，与原版完全互通并避免覆写旧 Grant 绑定的客户端记录
  const std::string client_key = computeClientKey(server_url, issuer, redirect_uri);

  // 用户显式配置的 clientId：绝不发起动态注册，标记待提交落盘以避免授权取消产生孤儿记录
  if (!cfg_.oauth_client_id.empty()) {
    McpOAuthClientInfo info;
    info.client_id = cfg_.oauth_client_id;
    info.token_endpoint_auth_method = "none";
    info.client_key = client_key;
    info.issuer = issuer;
    info.redirect_uris = {redirect_uri};
    info.dynamically_registered = false;
    info.pending_persist = true;
    return info;
  }

  // 优先复用 CredentialStore 中同 (serverUrl, issuer, redirectUri, scope) 且未过期的动态客户端记录
  if (!force_reregister && creds_) {
    auto cached_rec = creds_->readGrantJsonRecord(client_key);
    if (cached_rec && cached_rec.value().has_value() && cached_rec.value()->is_object()) {
      const auto& cr = *cached_rec.value();
      if (jsonStringOr(cr, "type") == "mcp-oauth-client" && jsonStringOr(cr, "issuer") == issuer &&
          cr.contains("information") && cr["information"].is_object()) {
        const auto& info_j = cr["information"];
        const std::string cached_cid = jsonStringOr(info_j, "client_id");
        if (!cached_cid.empty() && redirectUrisContain(info_j, redirect_uri) && !isClientSecretExpired(info_j)) {
          McpOAuthClientInfo info;
          info.client_id = cached_cid;
          info.client_secret = jsonStringOr(info_j, "client_secret");
          info.token_endpoint_auth_method = resolveClientAuthMethod(info_j, info.client_secret);
          info.client_key = client_key;
          info.issuer = issuer;
          info.dynamically_registered = true;
          info.reused_from_cache = true;
          info.pending_persist = false;
          return info;
        }
      }
    }
  }

  if (meta.registration_endpoint.empty()) {
    return Error::make(ErrorDomain::Mcp, "MCP_OAUTH_NO_CLIENT_ID",
                       "Server does not advertise dynamic registration and oauth_client_id is empty");
  }
  if (!isAllowedOAuthUrl(meta.registration_endpoint)) {
    return Error::make(ErrorDomain::Mcp, "MCP_OAUTH_BAD_REG_URL", "Unsafe OAuth registration_endpoint URL");
  }

  nlohmann::json reg = {
      {"client_name", "DeepSeek Harness"},
      {"redirect_uris", nlohmann::json::array({redirect_uri})},
      {"grant_types", nlohmann::json::array({"authorization_code", "refresh_token"})},
      {"response_types", nlohmann::json::array({"code"})},
      {"token_endpoint_auth_method", "none"},
  };
  if (const std::string scope = joinConfiguredScopes(cfg_.oauth_scopes); !scope.empty()) {
    reg["scope"] = scope;
  }

  net::HttpRequest req = makeOAuthHttpRequest("POST", meta.registration_endpoint);
  req.body = reg.dump();
  req.headers.emplace_back("Content-Type", "application/json");

  auto res = http_->sendBuffered(req, stop, 256u * 1024u);
  if (!res) return res.error();
  if (res.value().first.status_code < 200 || res.value().first.status_code >= 300) {
    return Error::make(ErrorDomain::Mcp, "MCP_OAUTH_REGISTER_FAILED",
                       "Dynamic OAuth client registration failed");
  }
  std::string& resp_body = res.value().second;
  struct BodyWipeGuard {
    std::string* body;
    ~BodyWipeGuard() {
      if (body && !body->empty()) {
        crypto::secureWipeMemory(body->data(), body->size());
        body->clear();
      }
    }
  } body_wiper{&resp_body};

  try {
    auto j = nlohmann::json::parse(resp_body);
    const std::string cid = jsonStringOr(j, "client_id");
    if (cid.empty()) {
      return Error::make(ErrorDomain::Mcp, "MCP_OAUTH_REGISTER_BAD_JSON",
                         "Registration response missing client_id");
    }
    McpOAuthClientInfo info;
    info.client_id = cid;
    info.client_secret = jsonStringOr(j, "client_secret");
    info.token_endpoint_auth_method = resolveClientAuthMethod(j, info.client_secret);
    info.client_key = client_key;
    info.issuer = issuer;
    info.dynamically_registered = true;
    info.reused_from_cache = false;
    info.pending_persist = true;
    info.redirect_uris = {redirect_uri};

    if (j.contains("redirect_uris") && j["redirect_uris"].is_array()) {
      std::vector<std::string> parsed_uris;
      for (const auto& u : j["redirect_uris"]) {
        if (u.is_string() && !u.get_ref<const std::string&>().empty()) {
          parsed_uris.push_back(u.get<std::string>());
        }
      }
      if (!parsed_uris.empty()) info.redirect_uris = std::move(parsed_uris);
      // 注册响应里的 redirect_uris 必须仍含本次请求的回调地址，否则回跳会被授权服务器拒绝
      if (!redirectUrisContain(j, redirect_uri)) {
        return Error::make(ErrorDomain::Mcp, "MCP_OAUTH_REGISTER_FAILED",
                           "Registration response redirect_uris does not include the requested redirect_uri");
      }
    }
    if (j.contains("client_secret_expires_at") && j["client_secret_expires_at"].is_number_integer()) {
      info.client_secret_expires_at = j["client_secret_expires_at"].get<int64_t>();
    }
    return info;
  } catch (...) {
    return Error::make(ErrorDomain::Mcp, "MCP_OAUTH_REGISTER_BAD_JSON",
                       "Registration response is not valid JSON");
  }
}

Result<void> McpOAuthClient::persistDynamicClientInfo(const McpOAuthClientInfo& info) {
  if (!info.pending_persist || !creds_) return Result<void>::success();
  if (info.client_key.empty() || info.client_id.empty()) {
    return Error::make(ErrorDomain::Mcp, "MCP_OAUTH_FAILED",
                       "Incomplete MCP OAuth client registration info");
  }
  nlohmann::json redirect_uris_arr = nlohmann::json::array();
  for (const auto& u : info.redirect_uris) {
    redirect_uris_arr.push_back(u);
  }
  nlohmann::json info_json = {
      {"client_id", info.client_id},
      {"redirect_uris", std::move(redirect_uris_arr)},
      {"token_endpoint_auth_method",
       info.token_endpoint_auth_method.empty() ? "none" : info.token_endpoint_auth_method},
  };
  if (!info.client_secret.empty()) {
    info_json["client_secret"] = info.client_secret;
  }
  if (info.client_secret_expires_at > 0) {
    info_json["client_secret_expires_at"] = info.client_secret_expires_at;
  }
  nlohmann::json client_rec = {
      {"version", 1},
      {"type", "mcp-oauth-client"},
      {"issuer", info.issuer},
      {"information", std::move(info_json)},
  };
  return creds_->modifyGrantJsonRecord(
      info.client_key,
      [client_rec = std::move(client_rec)](
          const std::optional<nlohmann::json>& current) -> Result<std::optional<nlohmann::json>> {
        if (current.has_value() &&
            (!current->is_object() || jsonStringOr(*current, "type") != "mcp-oauth-client")) {
          return Error::make(ErrorDomain::Mcp, "MCP_OAUTH_FAILED",
                             "MCP OAuth client record is incompatible");
        }
        return std::optional<nlohmann::json>(client_rec);
      });
}

Result<void> McpOAuthClient::invalidateDynamicClient(std::string_view client_key) {
  // 严格保留用户手填的 oauth_client_id，仅清理动态注册缓存
  if (!cfg_.oauth_client_id.empty() || !creds_ || client_key.empty()) {
    return Result<void>::success();
  }
  return creds_->deleteRecord(client_key);
}

Result<void> McpOAuthClient::commitGrant(const McpOAuthMetadata& meta,
                                         const std::string& client_id,
                                         const std::string& client_key,
                                         const nlohmann::json& token_response,
                                         const std::function<bool()>& can_commit) {
  if (!creds_) {
    return Error::make(ErrorDomain::Credential, "MCP_CREDENTIALS_UNAVAILABLE",
                       "Credential store unavailable");
  }
  const std::string access_token = jsonStringOr(token_response, "access_token");
  if (access_token.empty()) {
    return Error::make(ErrorDomain::Mcp, "MCP_OAUTH_NO_TOKEN", "Missing access_token in token response");
  }
  const std::string server_url = normalizeServerUrl(cfg_.url);
  const std::string issuer = !meta.issuer.empty() ? meta.issuer : originOfUrl(meta.token_endpoint);
  const std::string cfg_scope = joinConfiguredScopes(cfg_.oauth_scopes);

  nlohmann::json tokens = {
      {"access_token", access_token},
      {"token_type", jsonStringOr(token_response, "token_type", "Bearer")},
  };
  if (const std::string rt = jsonStringOr(token_response, "refresh_token"); !rt.empty()) {
    tokens["refresh_token"] = rt;
  }
  if (token_response.contains("scope") && token_response["scope"].is_string()) {
    tokens["scope"] = token_response["scope"];
  }
  if (token_response.contains("id_token") && token_response["id_token"].is_string()) {
    tokens["id_token"] = token_response["id_token"];
  }

  nlohmann::json payload = {
      {"version", 1},
      {"type", "mcp-oauth-grant"},
      {"id", crypto::randomUuidV4()},
      {"serverUrl", server_url},
      {"issuer", issuer},
      {"clientKey", client_key},
      {"clientId", client_id},
      {"resource", meta.resource_uri.empty() ? server_url : meta.resource_uri},
      {"metadata", {
          {"issuer", issuer},
          {"authorization_endpoint", meta.authorization_endpoint},
          {"token_endpoint", meta.token_endpoint},
          {"response_types_supported", nlohmann::json::array({"code"})},
          {"authorization_response_iss_parameter_supported", meta.authorization_response_iss_parameter_supported},
      }},
      {"tokens", std::move(tokens)},
  };
  if (const int64_t expires_in = safeExpiresInSeconds(token_response); expires_in > 0) {
    payload["expiresAt"] = expiresAtFromNowMs(expires_in);
  }
  if (!cfg_.oauth_client_id.empty()) payload["configuredClientId"] = cfg_.oauth_client_id;
  if (!cfg_scope.empty()) payload["configuredScope"] = cfg_scope;

  // 在单次跨进程 30s 文件锁内核验 can_commit 并原子写入 Grant 记录，彻底闭合与并发 signOut 的竞态窗口
  return creds_->modifyGrantJsonRecord(
      grantKey(),
      [payload = std::move(payload), &can_commit](
          const std::optional<nlohmann::json>&) -> Result<std::optional<nlohmann::json>> {
        if (can_commit && !can_commit()) {
          return Error::make(ErrorDomain::Cancelled, "MCP_OAUTH_COMMIT_ABORTED",
                             "Authorization commit aborted due to concurrent sign-out or retirement");
        }
        return std::optional<nlohmann::json>(payload);
      });
}

}  // namespace dsh::proto
