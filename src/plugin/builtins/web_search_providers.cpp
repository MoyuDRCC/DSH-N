#include "plugin/builtins/web_search_providers.h"

#include "account/client_identity.h"
#include "account/deepseek_account.h"
#include "base/utf.h"
#include "exec/tools/builtin_tools.h"
#include "net/url.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <optional>
#include <thread>
#include <unordered_map>

namespace dsh::plugin::web_search {

namespace {

std::string normalizeBillingValue(std::string v) {
  if (v == "api_key") return "api-key";
  return (v == "account" || v == "api-key" || v == "auto") ? v : std::string{"auto"};
}

std::string trimTrailingSlashes(std::string url) {
  while (!url.empty() && url.back() == '/') url.pop_back();
  return url;
}

// 推导 deepseek-official 的 Anthropic Messages 端点（仅使用 web-search-deepseek 作用域）
std::string resolveOfficialMessagesUrl(const WebPluginConfig& cfg) {
  std::string base = cfg.base_url;
  if (base.empty()) {
    if (const char* env_base = std::getenv("DEEPSEEK_SEARCH_BASE_URL"); env_base && *env_base) {
      base = trimTrailingSlashes(trimAsciiCopy(env_base));
    }
  }
  if (base.empty()) base = std::string(kDefaultOfficialBaseUrl);
  if (base.ends_with("/messages")) return base;
  if (base.ends_with("/anthropic")) return base + "/v1/messages";
  if (base == "https://api.deepseek.com") return base + "/anthropic/v1/messages";
  return base + "/messages";
}

struct ToolsEndpointTarget {
  std::string endpoint;
  std::string billing;
  std::string key_ref;
};

// 解析 deepseek-search-api / deepseek-fetch-api 独立端点与凭据作用域（与 base_url 完全隔离）
ToolsEndpointTarget resolveToolsTarget(const std::string& custom_base,
                                       const std::string& custom_ref,
                                       const std::string& default_billing,
                                       std::string_view suffix) {
  const bool has_custom = !custom_base.empty() || !custom_ref.empty();
  std::string base = custom_base.empty() ? std::string(kDefaultToolsApiBaseUrl)
                                         : trimTrailingSlashes(custom_base);
  std::string endpoint = base.ends_with(suffix) ? std::move(base) : (base + std::string(suffix));
  std::string billing = has_custom ? std::string{"api-key"} : default_billing;
  std::string key_ref = custom_ref.empty() ? std::string(kDefaultDeepSeekApiKeyRef) : custom_ref;
  return {std::move(endpoint), std::move(billing), std::move(key_ref)};
}

// 校验目标地址是否为官方 DeepSeek HTTPS 端点（防止账号会话 Token 泄露至第三方代理）
bool isOfficialDeepSeekUrl(std::string_view url) {
  auto parsed = net::parseHttpUrl(url);
  if (!parsed || parsed.value().scheme != "https") return false;
  std::string host = parsed.value().host;
  for (char& c : host) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return host == "deepseek.com" ||
         (host.size() > 13 && host.compare(host.size() - 13, 13, ".deepseek.com") == 0);
}

struct ResolvedWebCredential {
  SecretString secret;
  bool is_account = false;
};

// 解析 DeepSeek Web 请求凭据（默认共享 DEEPSEEK_API_KEY）
Result<ResolvedWebCredential> resolveDeepSeekWebToken(
    const WebProviderDeps& deps,
    std::string_view billing,
    std::string_view api_key_ref,
    std::string_view target_url,
    std::string_view active_llm_provider) {
  const auto acct_svc = deps.providers ? deps.providers->accountService() : nullptr;
  if (!deps.cred_store && !acct_svc) {
    return Error::make(ErrorDomain::Tool, "WEB_PROVIDER_CREDENTIAL_MISSING",
                       "Credential store is unavailable for DeepSeek Web API.");
  }

  const bool official_host = isOfficialDeepSeekUrl(target_url);
  auto tryAccount = [&]() -> std::optional<ResolvedWebCredential> {
    if (!official_host) return std::nullopt;
    if (acct_svc) {
      auto tok = acct_svc->resolveAccountToken();
      if (tok && tok.value().has_value() && !tok.value()->empty()) {
        return ResolvedWebCredential{std::move(*tok.value()), true};
      }
      return std::nullopt;
    }
    if (!deps.cred_store) return std::nullopt;
    if (auto rec = deps.cred_store->readGrantRecord(account::kAccountGrantKey); rec && rec.value().has_value()) {
      if (auto it = rec.value()->find("token"); it != rec.value()->end() && !it->second.empty()) {
        return ResolvedWebCredential{SecretString(it->second), true};
      }
    }
    return std::nullopt;
  };

  const std::string primary_ref =
      api_key_ref.empty() ? std::string(kDefaultDeepSeekApiKeyRef) : std::string(api_key_ref);
  auto tryApiKey = [&]() -> std::optional<ResolvedWebCredential> {
    if (!deps.cred_store) return std::nullopt;
    if (auto res = deps.cred_store->resolve(primary_ref);
        res && res.value().has_value() && !res.value()->secret.empty()) {
      return ResolvedWebCredential{std::move(res.value()->secret), false};
    }
    return std::nullopt;
  };

  const std::string mode = normalizeBillingValue(std::string(billing));
  if (mode == "account") {
    if (!official_host) {
      return Error::make(ErrorDomain::Tool, "WEB_PROVIDER_MISCONFIGURED",
                         "DeepSeek account credentials can only be sent to official *.deepseek.com endpoints.");
    }
    if (auto tok = tryAccount()) return std::move(*tok);
    return Error::make(ErrorDomain::Tool, "WEB_PROVIDER_CREDENTIAL_MISSING",
                       "DeepSeek account is not signed in. Sign in to DeepSeek or switch billing to API Key.");
  }
  if (mode == "api-key") {
    if (auto tok = tryApiKey()) return std::move(*tok);
    return Error::make(ErrorDomain::Tool, "WEB_PROVIDER_CREDENTIAL_MISSING",
                       "DeepSeek API key not found (ref: " + primary_ref + ").");
  }

  // auto 计费路由感知：official 路由仅使用 API Key，绝不回退消耗账号额度
  if (active_llm_provider == "deepseek-official") {
    if (auto tok = tryApiKey()) return std::move(*tok);
    return Error::make(ErrorDomain::Tool, "WEB_PROVIDER_CREDENTIAL_MISSING",
                       "DeepSeek API key not found (ref: " + primary_ref + ").");
  }
  const bool prefer_account =
      (deps.providers && deps.providers->routeUsesAccountBilling(active_llm_provider)) ||
      active_llm_provider == "deepseek-account";
  if (prefer_account) {
    if (auto tok = tryAccount()) return std::move(*tok);
    if (auto tok = tryApiKey()) return std::move(*tok);
  } else {
    if (auto tok = tryApiKey()) return std::move(*tok);
    if (auto tok = tryAccount()) return std::move(*tok);
  }
  return Error::make(ErrorDomain::Tool, "WEB_PROVIDER_CREDENTIAL_MISSING",
                     "Neither a DeepSeek API key (" + primary_ref +
                         ") nor a signed-in DeepSeek account session is configured.");
}

Result<nlohmann::json> postDeepSeekJson(const WebProviderDeps& deps,
                                        std::string_view subject,
                                        const std::string& url,
                                        const ResolvedWebCredential& cred,
                                        const nlohmann::json& payload,
                                        bool anthropic_headers,
                                        int timeout_ms,
                                        size_t max_response_bytes,
                                        std::stop_token stop) {
  if (!deps.http) {
    return Error::make(ErrorDomain::Tool, "WEB_PROVIDER_ERROR",
                       "HTTP transport unavailable for DeepSeek " + std::string(subject) + " API");
  }
  net::HttpRequest req;
  req.method = "POST";
  req.url = url;
  req.allow_redirects = false;
  req.idle_timeout_ms = timeout_ms;
  if (cred.is_account) {
    req.headers.emplace_back(std::string(account::kAccountTokenHeader), std::string(cred.secret.expose()));
    for (auto& kv : account::clientIdentityHeaders(true)) req.headers.push_back(std::move(kv));
  } else {
    req.headers.emplace_back("Authorization", "Bearer " + std::string(cred.secret.expose()));
  }
  if (anthropic_headers) {
    req.headers.emplace_back("anthropic-version", "2023-06-01");
    if (!cred.is_account) req.headers.emplace_back("x-api-key", std::string(cred.secret.expose()));
  }
  req.headers.emplace_back("Content-Type", "application/json");
  req.headers.emplace_back("Accept", "application/json");
  req.headers.emplace_back("User-Agent", net::defaultUserAgent());
  req.body = payload.dump();

  auto res = deps.http->sendBuffered(req, stop, max_response_bytes);
  if (!res) {
    return Error::make(ErrorDomain::Tool, res.error().code,
                       "DeepSeek " + std::string(subject) + " API failed [" + res.error().code +
                           "]: " + res.error().message);
  }
  const int status = res.value().first.status_code;
  const std::string body = utf::normalizePipeBytesToUtf8(res.value().second);
  if (status < 200 || status >= 300) {
    std::string hint;
    if (cred.is_account && (status == 401 || status == 403) &&
        account::DeepSeekAccountService::isTokenUnauthorizedResponse(status, body)) {
      if (deps.providers && deps.providers->accountService()) {
        deps.providers->accountService()->invalidateIfTokenMatches(cred.secret.expose());
      }
      hint = " (DeepSeek account session expired; please sign in again in Settings -> Account)";
    }
    return Error::make(ErrorDomain::Tool, "WEB_PROVIDER_ERROR",
                       "DeepSeek " + std::string(subject) + " API HTTP " + std::to_string(status) +
                           hint + ": " + utf::truncateUtf8Safe(body, 400, "…"));
  }
  try {
    if (auto j = nlohmann::json::parse(body); j.is_object()) return j;
  } catch (...) {}
  return Error::make(ErrorDomain::Tool, "WEB_PROVIDER_ERROR",
                     "DeepSeek " + std::string(subject) + " API returned an invalid response body");
}

std::string extractHumanUserText(const llm::Message& msg) {
  if (msg.role != llm::Message::Role::User || !msg.source.is_object() ||
      jsonString(msg.source, "kind") != "user") {
    return {};
  }
  std::string out;
  for (const auto& blk : msg.content) {
    if (blk.type == llm::ContentBlock::Type::Text && !blk.text.empty()) {
      if (!out.empty()) out.push_back('\n');
      out.append(blk.text);
    }
  }
  return trimAsciiCopy(out).empty() ? std::string{} : out;
}

}  // namespace

std::string jsonString(const nlohmann::json& obj, std::string_view key, std::string fallback) {
  if (!obj.is_object()) return fallback;
  auto it = obj.find(key);
  return (it != obj.end() && it->is_string()) ? it->get<std::string>() : fallback;
}

std::string trimAsciiCopy(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
  size_t e = s.size();
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
  return std::string(s.substr(b, e - b));
}

// 折叠空白并按 UTF-8 码点数截断（用于 ori_question 128 字符与 summary 800 字符裁剪）
std::string normalizeAndCapUtf8Chars(std::string_view raw, size_t max_chars) {
  std::string collapsed;
  collapsed.reserve(raw.size());
  bool prev_space = true;
  for (unsigned char c : raw) {
    if (c <= 0x20 || c == 0x7F) {
      if (!prev_space) { collapsed.push_back(' '); prev_space = true; }
    } else {
      collapsed.push_back(static_cast<char>(c));
      prev_space = false;
    }
  }
  if (!collapsed.empty() && collapsed.back() == ' ') collapsed.pop_back();
  size_t chars = 0, pos = 0;
  while (pos < collapsed.size()) {
    if ((static_cast<unsigned char>(collapsed[pos]) & 0xC0u) != 0x80u) {
      if (chars == max_chars) break;
      ++chars;
    }
    ++pos;
  }
  return collapsed.substr(0, pos);
}

WebPluginConfig parseWebPluginConfig(const nlohmann::json& j) {
  WebPluginConfig c;
  c.search_provider = jsonString(j, "search_provider", "auto");
  c.fetch_provider = jsonString(j, "fetch_provider", "http");
  c.search_billing = normalizeBillingValue(jsonString(j, "search_billing", "auto"));
  c.fetch_billing = normalizeBillingValue(jsonString(j, "fetch_billing", "auto"));
  c.api_key_ref = trimAsciiCopy(jsonString(j, "api_key_ref", std::string(kDefaultDeepSeekApiKeyRef)));
  if (c.api_key_ref.empty()) c.api_key_ref = std::string(kDefaultDeepSeekApiKeyRef);
  c.base_url = trimTrailingSlashes(trimAsciiCopy(jsonString(j, "base_url")));
  c.search_api_key_ref = trimAsciiCopy(jsonString(j, "search_api_key_ref"));
  c.search_base_url = trimTrailingSlashes(trimAsciiCopy(jsonString(j, "search_base_url")));
  c.fetch_api_key_ref = trimAsciiCopy(jsonString(j, "fetch_api_key_ref"));
  c.fetch_base_url = trimTrailingSlashes(trimAsciiCopy(jsonString(j, "fetch_base_url")));
  c.result_count = std::clamp(llm::jsonIntOr(j, "result_count", 10), 1, 50);
  c.max_uses = std::max(1, llm::jsonIntOr(j, "max_uses", 5));
  c.timeout_ms = std::clamp(llm::jsonIntOr(j, "timeout_ms", 30'000), 2'000, 120'000);
  c.block_private_ip = llm::jsonBoolOr(j, "block_private_ip", false);
  return c;
}

bool SlidingWindowRateLimiter::acquire(std::stop_token stop) {
  for (;;) {
    if (stop.stop_requested()) return false;
    std::chrono::milliseconds sleep_for{0};
    {
      std::scoped_lock lk(mu_);
      const auto now = std::chrono::steady_clock::now();
      while (!window_.empty() && (now - window_.front()) >= std::chrono::seconds(1)) window_.pop_front();
      if (window_.size() < max_per_sec_) {
        window_.push_back(now);
        return true;
      }
      const auto wait_dur = std::chrono::seconds(1) - (now - window_.front());
      sleep_for = std::chrono::duration_cast<std::chrono::milliseconds>(wait_dur) + std::chrono::milliseconds(5);
    }
    std::this_thread::sleep_for(std::min<std::chrono::milliseconds>(sleep_for, std::chrono::milliseconds(25)));
  }
}

std::string lookupSessionLlmProvider(const std::weak_ptr<agent::SessionManager>& weak_smgr,
                                     std::string_view session_id) {
  if (auto smgr = weak_smgr.lock()) {
    if (auto loop = smgr->findLiveSession(session_id)) return loop->options().selection.provider;
  }
  return {};
}

// 从当前活跃会话（或历史事件日志）读取最近一条人类用户提问，用于 deepseek-search-api 的 ori_question
std::string lookupLatestUserQuestion(const std::weak_ptr<agent::SessionManager>& weak_smgr,
                                     std::string_view session_id) {
  auto smgr = weak_smgr.lock();
  if (!smgr || session_id.empty()) return {};
  if (auto loop = smgr->findLiveSession(session_id)) {
    const auto msgs = loop->deriveMessagesSnapshot();
    for (auto it = msgs.rbegin(); it != msgs.rend(); ++it) {
      if (auto txt = extractHumanUserText(*it); !txt.empty()) return txt;
    }
    return {};
  }
  const auto evs = smgr->readKnownSessionEvents(session_id);
  for (auto it = evs.rbegin(); it != evs.rend(); ++it) {
    if (it->type != "user/message" || !it->data.is_object()) continue;
    const nlohmann::json& raw =
        (it->data.contains("message") && it->data["message"].is_object()) ? it->data["message"] : it->data;
    llm::Message m = llm::messageFromJson(raw);
    m.role = llm::Message::Role::User;
    if (auto txt = extractHumanUserText(m); !txt.empty()) return txt;
  }
  return {};
}

SingleSearchOutcome runOfficialServerSearchSingle(const WebProviderDeps& deps,
                                                  const std::string& query,
                                                  const WebPluginConfig& cfg,
                                                  std::string_view active_prov,
                                                  std::stop_token stop) {
  SingleSearchOutcome out;
  out.provider_used = "deepseek-official";
  const std::string messages_url = resolveOfficialMessagesUrl(cfg);
  // deepseek-official 仅由会话是否处于账号路由决定是否优先账号凭据，绝不读取 search_billing
  const bool account_conversation =
      (active_prov == "deepseek-account") ||
      (deps.providers && deps.providers->routeUsesAccountBilling(active_prov));
  auto cred = resolveDeepSeekWebToken(
      deps, account_conversation ? "auto" : "api-key", cfg.api_key_ref, messages_url, active_prov);
  if (!cred) {
    out.error = cred.error().code + ": " + cred.error().message;
    return out;
  }

  nlohmann::json payload = {
      {"model", "deepseek-v4-flash"},
      {"max_tokens", 4096},
      {"thinking", {{"type", "disabled"}}},
      {"tools", nlohmann::json::array({{{"type", "web_search_20250305"}, {"name", "web_search"}, {"max_uses", cfg.max_uses}}})},
      {"messages", nlohmann::json::array({{{"role", "user"}, {"content", "Perform a web search for the query: " + query}}})},
  };
  auto res = postDeepSeekJson(deps, "Official Search", messages_url, cred.value(), payload,
                              true, std::max(cfg.timeout_ms, 60'000), 4u * 1024u * 1024u, stop);
  if (!res) { out.error = res.error().message; return out; }

  const auto& j = res.value();
  if (!j.contains("content") || !j["content"].is_array()) {
    out.error = "WEB_PROVIDER_ERROR: DeepSeek Official Search returned no content blocks";
    return out;
  }

  // 从 text 块的 citations 中收集 url -> cited_text 作为空摘要回退，仍丢弃自由生成的正文文本
  std::unordered_map<std::string, std::string> cited_by_url;
  for (const auto& blk : j["content"]) {
    if (!blk.is_object() || jsonString(blk, "type") != "text") continue;
    auto cit_it = blk.find("citations");
    if (cit_it == blk.end() || !cit_it->is_array()) continue;
    for (const auto& cit : *cit_it) {
      if (!cit.is_object()) continue;
      std::string u = jsonString(cit, "url");
      std::string ct = jsonString(cit, "cited_text");
      for (char& ch : ct) if (ch == '\r' || ch == '\n' || ch == '\t') ch = ' ';
      ct = utf::truncateUtf8Safe(trimAsciiCopy(ct), 500, "…");
      if (!u.empty() && !ct.empty() && !cited_by_url.contains(u)) cited_by_url.emplace(std::move(u), std::move(ct));
    }
  }

  auto upsertHit = [&](std::string url, std::string title, std::string snippet, std::string date) {
    if (url.empty()) return;
    for (auto& existing : out.hits) {
      if (existing.url == url) {
        if (existing.title.empty() && !title.empty()) existing.title = std::move(title);
        if (existing.snippet.empty() && !snippet.empty()) existing.snippet = std::move(snippet);
        if (existing.date.empty() && !date.empty()) existing.date = std::move(date);
        return;
      }
    }
    out.hits.push_back({std::move(title), std::move(url), std::move(snippet), {}, std::move(date)});
  };

  // 仅采信服务端 web_search_tool_result 结构化结果块，丢弃自由生成的 assistant 文本块
  bool saw_tool_result = false;
  for (const auto& blk : j["content"]) {
    if (!blk.is_object() || jsonString(blk, "type") != "web_search_tool_result" || !blk.contains("content")) continue;
    saw_tool_result = true;
    const auto& c = blk["content"];
    if (c.is_array()) {
      for (const auto& item : c) {
        if (!item.is_object() || jsonString(item, "type") != "web_search_result") continue;
        std::string url = jsonString(item, "url");
        std::string snippet = jsonString(item, "snippet");
        if (snippet.empty()) {
          if (auto cit = cited_by_url.find(url); cit != cited_by_url.end()) snippet = cit->second;
        }
        std::string date = jsonString(item, "page_age");
        if (date.empty()) date = jsonString(item, "date");
        upsertHit(std::move(url), jsonString(item, "title"), std::move(snippet), std::move(date));
      }
    } else if (c.is_object() && jsonString(c, "type") == "web_search_tool_result_error") {
      const std::string ec = jsonString(c, "error_code");
      out.error = "WEB_PROVIDER_ERROR: " + (ec.empty() ? std::string{"search_tool_error"} : ec);
    }
  }

  if (!saw_tool_result || out.hits.empty()) {
    if (out.error.empty()) out.error = "WEB_PROVIDER_ERROR: No web_search_tool_result returned";
    return out;
  }
  out.ok = true;
  return out;
}

SingleSearchOutcome runSearchApiSingle(const WebProviderDeps& deps,
                                       SlidingWindowRateLimiter& limiter,
                                       const std::string& query,
                                       const std::string& ori_question,
                                       int limit,
                                       const WebPluginConfig& cfg,
                                       std::string_view active_prov,
                                       std::stop_token stop) {
  SingleSearchOutcome out;
  out.provider_used = "deepseek-search-api";
  const auto target = resolveToolsTarget(cfg.search_base_url, cfg.search_api_key_ref, cfg.search_billing, "/search");
  auto cred = resolveDeepSeekWebToken(deps, target.billing, target.key_ref, target.endpoint, active_prov);
  if (!cred) { out.error = cred.error().code + ": " + cred.error().message; return out; }
  if (!limiter.acquire(stop)) {
    out.error = "CANCELLED: Search cancelled while waiting for rate limit slot";
    return out;
  }

  nlohmann::json req_body = {{"query", query}, {"count", limit}, {"need_content", false}};
  if (!ori_question.empty()) req_body["ori_question"] = ori_question;
  auto res = postDeepSeekJson(deps, "Search", target.endpoint, cred.value(), req_body, false, cfg.timeout_ms,
                              2u * 1024u * 1024u, stop);
  if (!res) { out.error = res.error().message; return out; }
  const auto& j = res.value();
  if (!j.contains("results") || !j["results"].is_array()) {
    out.error = "WEB_PROVIDER_ERROR: DeepSeek Search API returned an invalid response body";
    return out;
  }
  for (const auto& item : j["results"]) {
    if (!item.is_object()) continue;
    const std::string link = jsonString(item, "url");
    if (link.empty()) continue;
    std::string snippet = jsonString(item, "snippet");
    std::string summary = normalizeAndCapUtf8Chars(jsonString(item, "summary"), 800);
    if (summary == snippet) summary.clear();
    out.hits.push_back({jsonString(item, "title"), link, std::move(snippet), std::move(summary), jsonString(item, "date")});
  }
  out.ok = true;
  return out;
}

agent::ToolResult runDeepSeekFetchApi(const WebProviderDeps& deps,
                                      const std::string& target_url,
                                      const WebPluginConfig& cfg,
                                      std::string_view active_prov,
                                      const agent::ToolExecutionContext& ctx) {
  if (trimAsciiCopy(target_url).empty()) return {"url must be a non-empty string", true, std::nullopt};
  const auto target = resolveToolsTarget(cfg.fetch_base_url, cfg.fetch_api_key_ref, cfg.fetch_billing, "/fetch");
  auto cred = resolveDeepSeekWebToken(deps, target.billing, target.key_ref, target.endpoint, active_prov);
  if (!cred) return {cred.error().code + ": " + cred.error().message, true, std::nullopt};

  auto res = postDeepSeekJson(deps, "Fetch", target.endpoint, cred.value(),
                              nlohmann::json{{"url", target_url}}, false, cfg.timeout_ms,
                              5u * 1024u * 1024u, ctx.stop);
  if (!res) return {res.error().message, true, std::nullopt};
  const auto& j = res.value();
  if (!j.contains("content") || !j["content"].is_string()) {
    return {"WEB_PROVIDER_ERROR: DeepSeek Fetch API returned an invalid response body", true, std::nullopt};
  }

  std::string body = j["content"].get<std::string>();
  bool truncated = false;
  if (body.size() > 200'000) {
    body = utf::capUtf8Prefix(body, 200'000);
    truncated = true;
  }
  const int status_code = llm::jsonIntOr(j, "status_code", llm::jsonIntOr(j, "statusCode", 200));
  std::string output = "Fetched " + target_url + " (HTTP " + std::to_string(status_code) + ")\n\n" +
                       std::string(kExternalWebNotice) + "\n\n" + body;
  if (truncated) output += "\n\n(Content truncated. Fetch a more specific URL or section for the full text.)";
  agent::ToolResult tr{
      std::move(output), false,
      nlohmann::json{{"cardType", "web_fetch"}, {"url", target_url}, {"statusCode", status_code},
                     {"provider", "deepseek-fetch-api"}, {"truncated", truncated}},
  };
  if (ctx.for_program) {
    tr.program_value = nlohmann::json{
        {"url", target_url}, {"statusCode", status_code},
        {"body", {{"kind", "text"}, {"content", std::move(body)}}}, {"truncated", truncated},
    };
  }
  return tr;
}

agent::ToolResult runDirectHttpFetch(const std::shared_ptr<net::IHttpTransport>& http,
                                     const WebPluginConfig& cfg,
                                     const nlohmann::json& args,
                                     const agent::ToolExecutionContext& ctx) {
  auto direct = exec::makeWebFetchTool(http, cfg.block_private_ip, cfg.timeout_ms, 5u * 1024u * 1024u);
  return direct->execute(args, ctx);
}

}  // namespace dsh::plugin::web_search
