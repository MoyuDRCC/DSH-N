#include "compat/mcp_server_validation.h"

#include "compat/cordis_yaml_utils.h"
#include "compat/credential_template.h"

#include <cctype>
#include <unordered_set>

namespace dsh::compat {

namespace {

std::string toLowerAscii(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

std::vector<std::string> splitWhitespaceTokens(std::string_view s) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    const size_t start = i;
    while (i < s.size() && s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n') ++i;
    if (i > start) out.emplace_back(s.substr(start, i - start));
  }
  return out;
}

std::string joinWithSpace(const std::vector<std::string>& items) {
  std::string out;
  for (size_t i = 0; i < items.size(); ++i) {
    if (i > 0) out.push_back(' ');
    out.append(items[i]);
  }
  return out;
}

// 校验远程服务器 URL 必须为合法 http:// 或 https:// 绝对地址
bool isValidHttpUrl(std::string_view raw) noexcept {
  size_t b = 0;
  while (b < raw.size() && (raw[b] == ' ' || raw[b] == '\t' || raw[b] == '\r' || raw[b] == '\n')) ++b;
  size_t e = raw.size();
  while (e > b && (raw[e - 1] == ' ' || raw[e - 1] == '\t' || raw[e - 1] == '\r' || raw[e - 1] == '\n')) --e;
  const std::string_view s = raw.substr(b, e - b);

  size_t scheme_len = 0;
  if (s.size() >= 7 &&
      (s[0] == 'h' || s[0] == 'H') && (s[1] == 't' || s[1] == 'T') &&
      (s[2] == 't' || s[2] == 'T') && (s[3] == 'p' || s[3] == 'P')) {
    if (s.substr(4, 3) == "://") {
      scheme_len = 7;
    } else if (s.size() >= 8 && (s[4] == 's' || s[4] == 'S') && s.substr(5, 3) == "://") {
      scheme_len = 8;
    }
  }
  if (scheme_len == 0) return false;

  const std::string_view rest = s.substr(scheme_len);
  for (unsigned char c : rest) {
    if (c < 0x20 || c == 0x7F) return false;
  }

  size_t auth_end = rest.find_first_of("/?#");
  if (auth_end == std::string_view::npos) auth_end = rest.size();
  std::string_view authority = rest.substr(0, auth_end);
  if (authority.empty()) return false;

  // 剥离可选 userinfo@
  if (const size_t at = authority.rfind('@'); at != std::string_view::npos) {
    authority = authority.substr(at + 1);
    if (authority.empty()) return false;
  }

  std::string_view host;
  std::string_view port;
  bool has_port = false;
  if (authority.front() == '[') {
    const size_t rb = authority.find(']');
    if (rb == std::string_view::npos || rb <= 1) return false;
    host = authority.substr(1, rb - 1);
    for (unsigned char c : host) {
      const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                      (c >= 'A' && c <= 'F') || c == ':' || c == '.';
      if (!ok) return false;
    }
    if (rb + 1 < authority.size()) {
      if (authority[rb + 1] != ':') return false;
      has_port = true;
      port = authority.substr(rb + 2);
    }
  } else {
    const size_t colon = authority.find(':');
    if (colon != std::string_view::npos) {
      if (authority.find(':', colon + 1) != std::string_view::npos) return false;
      host = authority.substr(0, colon);
      has_port = true;
      port = authority.substr(colon + 1);
    } else {
      host = authority;
    }
    if (host.empty()) return false;
    for (unsigned char c : host) {
      if (c <= 0x20 || c == 0x7F || c == '<' || c == '>' || c == '"' || c == '\'' ||
          c == '\\' || c == '^' || c == '{' || c == '}' || c == '|' || c == '[' || c == ']') {
        return false;
      }
    }
  }

  if (has_port && !port.empty()) {
    if (port.size() > 5) return false;
    uint32_t port_num = 0;
    for (char c : port) {
      if (c < '0' || c > '9') return false;
      port_num = port_num * 10u + static_cast<uint32_t>(c - '0');
    }
    if (port_num > 65535u) return false;
  }
  return true;
}

std::string effectiveRowRef(std::string_view server_name,
                            std::string_view prefix,
                            const McpDraftRow& row) {
  if (row.ref.has_value() && !row.ref->empty()) return *row.ref;
  return makeMcpCredentialRef(server_name, std::string(prefix) + "_" + yaml::trim(row.key));
}

McpDraftRow makeDraftRowFromPair(const std::string& key, const std::string& val) {
  std::string ref;
  if (isExactCredentialTemplate(val, &ref)) {
    return McpDraftRow{key, {}, true, std::move(ref)};
  }
  return McpDraftRow{key, val, false, std::nullopt};
}

}  // namespace

McpServerDraft makeEmptyMcpServerDraft() {
  return McpServerDraft{};
}

bool isValidMcpServerName(std::string_view name) noexcept {
  if (name.empty() || name.size() > 32) return false;
  for (unsigned char c : name) {
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-';
    if (!ok) return false;
  }
  return true;
}

bool isValidMcpOAuthServerName(std::string_view name) noexcept {
  if (name.empty()) return false;
  if (name.front() < 'a' || name.front() > 'z') return false;
  for (size_t i = 1; i < name.size(); ++i) {
    const char c = name[i];
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
  }
  return true;
}

std::vector<McpDraftProblem> validateMcpServerDraft(
    const McpServerDraft& draft,
    const std::vector<std::string>& existing_server_names,
    const std::vector<std::string>& reserved_official_names) {
  std::vector<McpDraftProblem> problems;

  // 1 & 2: 名称合法性与归一化撞名校验（大小写 / '-' / '_' 归一化到同一凭据前缀视为重名）
  const bool valid_name = isValidMcpServerName(draft.name);
  if (!valid_name) {
    problems.push_back({"name-invalid", draft.name});
  } else {
    const std::string norm_name = makeMcpCredentialRef(draft.name, "");
    std::string colliding;
    for (const auto& other : existing_server_names) {
      if (makeMcpCredentialRef(other, "") == norm_name) {
        colliding = other;
        break;
      }
    }
    if (colliding.empty()) {
      for (const auto& other : reserved_official_names) {
        if (makeMcpCredentialRef(other, "") == norm_name) {
          colliding = other;
          break;
        }
      }
    }
    if (!colliding.empty()) {
      problems.push_back({"name-taken", colliding});
    }
  }

  const bool is_stdio = (draft.transport == "stdio");
  const auto& keyed = is_stdio ? draft.env : draft.headers;
  const std::string_view ref_prefix = is_stdio ? "ENV" : "HEADER";

  // 3: 键名必填
  for (const auto& row : keyed) {
    if (yaml::trim(row.key).empty()) {
      problems.push_back({"row-key-missing", {}});
      break;
    }
  }

  // 4: 禁止保留表达式键 __jsExpr（防 Cordis Loader 求值注入）
  for (const auto& row : keyed) {
    if (yaml::trim(row.key) == "__jsExpr") {
      problems.push_back({"row-key-reserved", "__jsExpr"});
      break;
    }
  }

  // 5: 归一化键名重复或密文行（含 Bearer token）凭据引用冲突
  {
    std::unordered_set<std::string> seen_norm_keys;
    std::unordered_set<std::string> seen_refs;
    std::string dup_detail;
    for (const auto& row : keyed) {
      const std::string tk = yaml::trim(row.key);
      const std::string nk = makeMcpCredentialRef("", tk);
      if (!seen_norm_keys.insert(nk).second && dup_detail.empty()) {
        dup_detail = tk;
      }
      if (row.secret) {
        const std::string r = effectiveRowRef(draft.name, ref_prefix, row);
        if (!seen_refs.insert(r).second && dup_detail.empty()) {
          dup_detail = r;
        }
      }
    }
    if (!is_stdio && draft.auth == "token") {
      const std::string tok_ref =
          (draft.token_ref.has_value() && !draft.token_ref->empty())
              ? *draft.token_ref
              : makeMcpCredentialRef(draft.name, "TOKEN");
      if (!seen_refs.insert(tok_ref).second && dup_detail.empty()) {
        dup_detail = tok_ref;
      }
    }
    if (!dup_detail.empty() || seen_norm_keys.size() != keyed.size()) {
      problems.push_back({"row-key-duplicate", dup_detail});
    }
  }

  // 6: 新建密文行必须输入密钥值
  for (const auto& row : keyed) {
    if (row.secret && row.value.empty() && (!row.ref.has_value() || row.ref->empty())) {
      problems.push_back({"row-secret-missing", yaml::trim(row.key)});
      break;
    }
  }

  // 7: stdio 模式仅需继续校验 command 必填
  if (is_stdio) {
    if (yaml::trim(draft.command).empty()) {
      problems.push_back({"command-missing", {}});
    }
    return problems;
  }

  // 8: 远程模式 URL 必须为合法 http/https
  if (!isValidHttpUrl(draft.url)) {
    problems.push_back({"url-invalid", draft.url});
  }

  // 9: Bearer Token 模式缺失新值且无既有引用
  if (draft.auth == "token" && draft.token.empty() &&
      (!draft.token_ref.has_value() || draft.token_ref->empty())) {
    problems.push_back({"token-missing", {}});
  }

  // 10: OAuth 模式无既有自定义 credentialKey 时，服务器名必须满足小写连字符凭据段格式
  if (draft.auth == "oauth" && draft.oauth_credential_key.empty() &&
      valid_name && !isValidMcpOAuthServerName(draft.name)) {
    problems.push_back({"name-oauth", draft.name});
  }

  // 11: 非无认证模式下禁止在 headers 中手动填写 Authorization
  if (draft.auth != "none") {
    for (const auto& row : draft.headers) {
      if (toLowerAscii(yaml::trim(row.key)) == "authorization") {
        problems.push_back({"authorization-header", yaml::trim(row.key)});
        break;
      }
    }
  }

  return problems;
}

McpServerDraft draftFromMcpServerConfig(const McpServerConfig& cfg) {
  McpServerDraft draft;
  draft.name = cfg.name;
  draft.transport = (cfg.transport == "stdio") ? "stdio" : "streamable-http";
  draft.command = cfg.command;
  draft.args = cfg.args;
  draft.cwd = cfg.cwd;
  draft.url = cfg.url;
  draft.oauth_client_id = cfg.oauth_client_id;
  draft.oauth_scope = joinWithSpace(cfg.oauth_scopes);
  draft.oauth_credential_key = cfg.oauth_credential_key;

  // 严格匹配 `^Bearer \$\{credential:REF\}$` 的首个 Authorization 请求头提升为 auth="token"
  size_t promoted_auth_idx = cfg.headers.size();
  std::string bearer_ref;
  for (size_t i = 0; i < cfg.headers.size(); ++i) {
    if (toLowerAscii(cfg.headers[i].first) == "authorization") {
      if (isExactBearerCredentialHeader(cfg.headers[i].second, &bearer_ref)) {
        promoted_auth_idx = i;
      }
      break;
    }
  }

  if (promoted_auth_idx < cfg.headers.size()) {
    draft.auth = "token";
    draft.token_ref = std::move(bearer_ref);
  } else if (cfg.auth_mode == "oauth") {
    draft.auth = "oauth";
  } else {
    draft.auth = "none";
  }

  draft.headers.reserve(cfg.headers.size());
  for (size_t i = 0; i < cfg.headers.size(); ++i) {
    if (i == promoted_auth_idx) continue;
    draft.headers.push_back(makeDraftRowFromPair(cfg.headers[i].first, cfg.headers[i].second));
  }

  draft.env.reserve(cfg.env.size());
  for (const auto& [k, v] : cfg.env) {
    draft.env.push_back(makeDraftRowFromPair(k, v));
  }

  return draft;
}

McpServerConfig buildMcpServerConfigFromDraft(
    const McpServerDraft& draft,
    const std::optional<McpServerConfig>& prev_opt,
    std::vector<McpDraftSecret>* out_new_secrets) {
  McpServerConfig cfg = prev_opt.value_or(McpServerConfig{});
  const std::string prev_oauth_cred_key = cfg.oauth_credential_key;

  if (!prev_opt.has_value()) {
    cfg.cordis_row_id = "mcp-server-" + draft.name;
    cfg.cordis_module_name = "@deepseek-ai/dsh-mcp-manager/server";
    cfg.tool_loading = "eager";
    cfg.disabled = false;
    cfg.inherited = false;
  } else if (cfg.cordis_row_id.empty()) {
    cfg.cordis_row_id = "mcp-server-" + draft.name;
  }
  if (cfg.cordis_module_name.empty()) {
    cfg.cordis_module_name = "@deepseek-ai/dsh-mcp-manager/server";
  }
  cfg.uneditable = false;
  cfg.raw_uneditable_block.clear();

  cfg.name = draft.name;
  cfg.transport = (draft.transport == "stdio") ? "stdio" : "streamable-http";
  cfg.command.clear();
  cfg.args.clear();
  cfg.cwd.clear();
  cfg.env.clear();
  cfg.url.clear();
  cfg.headers.clear();
  cfg.auth_mode = "none";
  cfg.oauth_client_id.clear();
  cfg.oauth_scopes.clear();
  cfg.oauth_credential_key.clear();

  if (cfg.transport == "stdio") {
    cfg.command = yaml::trim(draft.command);
    for (const auto& a : draft.args) {
      std::string ta = yaml::trim(a);
      if (!ta.empty()) cfg.args.push_back(std::move(ta));
    }
    cfg.cwd = yaml::trim(draft.cwd);
    for (const auto& row : draft.env) {
      std::string k = yaml::trim(row.key);
      if (!row.secret) {
        cfg.env.emplace_back(std::move(k), row.value);
      } else {
        std::string ref = effectiveRowRef(draft.name, "ENV", row);
        if (!row.value.empty() && out_new_secrets != nullptr) {
          out_new_secrets->push_back({ref, row.value});
        }
        cfg.env.emplace_back(std::move(k), "${credential:" + ref + "}");
      }
    }
    return cfg;
  }

  cfg.url = yaml::trim(draft.url);
  for (const auto& row : draft.headers) {
    std::string k = yaml::trim(row.key);
    if (!row.secret) {
      cfg.headers.emplace_back(std::move(k), row.value);
    } else {
      std::string ref = effectiveRowRef(draft.name, "HEADER", row);
      if (!row.value.empty() && out_new_secrets != nullptr) {
        out_new_secrets->push_back({ref, row.value});
      }
      cfg.headers.emplace_back(std::move(k), "${credential:" + ref + "}");
    }
  }

  if (draft.auth == "token") {
    const std::string ref =
        (draft.token_ref.has_value() && !draft.token_ref->empty())
            ? *draft.token_ref
            : makeMcpCredentialRef(draft.name, "TOKEN");
    if (!draft.token.empty() && out_new_secrets != nullptr) {
      out_new_secrets->push_back({ref, draft.token});
    }
    cfg.headers.emplace_back("Authorization", "Bearer ${credential:" + ref + "}");
  } else if (draft.auth == "oauth") {
    cfg.auth_mode = "oauth";
    if (!prev_oauth_cred_key.empty()) {
      cfg.oauth_credential_key = prev_oauth_cred_key;
    } else if (!draft.oauth_credential_key.empty()) {
      cfg.oauth_credential_key = draft.oauth_credential_key;
    } else {
      cfg.oauth_credential_key = "mcp-client/" + draft.name;
    }
    cfg.oauth_client_id = yaml::trim(draft.oauth_client_id);
    cfg.oauth_scopes = splitWhitespaceTokens(draft.oauth_scope);
  }

  return cfg;
}

}  // namespace dsh::compat
