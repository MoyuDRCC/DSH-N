#include "compat/credential_template.h"

#include "compat/config_store.h"
#include "compat/credentials.h"

#include <unordered_map>
#include <unordered_set>

namespace dsh::compat {

namespace {

constexpr std::string_view kCredPrefix = "${credential:";
constexpr std::string_view kBearerPrefix = "Bearer ";

// 尝试在 s[pos..] 处匹配合法 `${credential:([A-Za-z_][A-Za-z0-9_]*)}`；成功返回闭合 `}` 之后的索引
bool matchCredentialTokenAt(std::string_view s, size_t pos, std::string_view& out_ref, size_t& out_next) noexcept {
  if (pos + kCredPrefix.size() + 2 > s.size()) return false;
  if (s.substr(pos, kCredPrefix.size()) != kCredPrefix) return false;
  const size_t ref_start = pos + kCredPrefix.size();
  const size_t close = s.find('}', ref_start);
  if (close == std::string_view::npos || close == ref_start) return false;
  const std::string_view candidate = s.substr(ref_start, close - ref_start);
  if (!CredentialStore::isValidRefName(candidate)) return false;
  out_ref = candidate;
  out_next = close + 1;
  return true;
}

}  // namespace

std::string makeMcpCredentialRef(std::string_view server, std::string_view field) {
  std::string out;
  out.reserve(4 + server.size() + 1 + field.size());
  out.append("MCP_");
  auto appendNormalized = [&](std::string_view sv) {
    for (unsigned char c : sv) {
      if (c >= 'a' && c <= 'z') {
        out.push_back(static_cast<char>(c - 'a' + 'A'));
      } else if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_') {
        out.push_back(static_cast<char>(c));
      } else {
        out.push_back('_');
      }
    }
  };
  appendNormalized(server);
  out.push_back('_');
  appendNormalized(field);
  return out;
}

bool containsTemplateExpr(std::string_view s) noexcept {
  size_t pos = 0;
  while (pos < s.size()) {
    const size_t open = s.find("${", pos);
    if (open == std::string_view::npos) return false;
    if (s.find('}', open + 2) != std::string_view::npos) return true;
    return false;
  }
  return false;
}

bool isExactCredentialTemplate(std::string_view val, std::string* out_ref) noexcept {
  std::string_view ref;
  size_t next = 0;
  if (!matchCredentialTokenAt(val, 0, ref, next) || next != val.size()) return false;
  if (out_ref != nullptr) *out_ref = std::string(ref);
  return true;
}

bool isExactBearerCredentialHeader(std::string_view val, std::string* out_ref) noexcept {
  if (!val.starts_with(kBearerPrefix)) return false;
  return isExactCredentialTemplate(val.substr(kBearerPrefix.size()), out_ref);
}

Result<void> validateCredentialTemplateSyntax(std::string_view raw, std::string_view where) {
  size_t pos = 0;
  while (pos < raw.size()) {
    const size_t open = raw.find("${", pos);
    if (open == std::string_view::npos) break;
    const size_t close = raw.find('}', open + 2);
    if (close == std::string_view::npos) break;
    const std::string_view expr = raw.substr(open, close - open + 1);
    if (!isExactCredentialTemplate(expr)) {
      std::string msg;
      if (!where.empty()) {
        msg.append(where);
        msg.append(": ");
      }
      msg.append("invalid credential template expression");
      return Error::make(ErrorDomain::Format, "INVALID_CREDENTIAL_TEMPLATE", std::move(msg));
    }
    pos = close + 1;
  }
  return Result<void>::success();
}

std::vector<std::string> extractCredentialRefsFromString(std::string_view s) {
  std::vector<std::string> refs;
  size_t pos = 0;
  while (pos < s.size()) {
    const size_t open = s.find(kCredPrefix, pos);
    if (open == std::string_view::npos) break;
    std::string_view ref;
    size_t next = 0;
    if (matchCredentialTokenAt(s, open, ref, next)) {
      refs.emplace_back(ref);
      pos = next;
    } else {
      pos = open + kCredPrefix.size();
    }
  }
  return refs;
}

Result<std::string> resolveCredentialTemplates(std::string_view raw, const CredentialStore& creds) {
  std::string out;
  out.reserve(raw.size());
  // 单次展开内缓存已解析凭据，避免同一字符串重复读取 .credentials.yaml
  std::unordered_map<std::string, SecretString> resolved_cache;

  auto wipeOut = [&]() noexcept {
    if (!out.empty()) {
      secureWipeMemory(out.data(), out.size());
      out.clear();
    }
  };

  size_t cursor = 0;
  while (cursor < raw.size()) {
    const size_t open = raw.find(kCredPrefix, cursor);
    if (open == std::string_view::npos) {
      out.append(raw.substr(cursor));
      break;
    }
    std::string_view ref;
    size_t next = 0;
    if (!matchCredentialTokenAt(raw, open, ref, next)) {
      out.append(raw.substr(cursor, open - cursor + kCredPrefix.size()));
      cursor = open + kCredPrefix.size();
      continue;
    }
    out.append(raw.substr(cursor, open - cursor));

    const std::string ref_key(ref);
    auto it = resolved_cache.find(ref_key);
    if (it == resolved_cache.end()) {
      auto res = creds.resolve(ref);
      if (!res) {
        wipeOut();
        return res.error();
      }
      if (!res.value().has_value() || res.value()->secret.empty()) {
        wipeOut();
        // 仅回传缺失的 ref 键名，绝不暴露任何已展开的明文上下文
        return Error::make(ErrorDomain::Credential, "MISSING_CREDENTIAL", ref_key);
      }
      it = resolved_cache.emplace(ref_key, std::move(res.value()->secret)).first;
    }
    out.append(it->second.expose());
    cursor = next;
  }
  return out;
}

std::vector<std::string> extractMcpServerCredentialRefs(const McpServerConfig& cfg) {
  std::vector<std::string> out;
  std::unordered_set<std::string> seen;
  auto collect = [&](std::string_view sv) {
    for (auto& ref : extractCredentialRefsFromString(sv)) {
      if (seen.insert(ref).second) {
        out.push_back(std::move(ref));
      }
    }
  };

  collect(cfg.url);
  for (const auto& [_, hv] : cfg.headers) collect(hv);
  collect(cfg.command);
  for (const auto& arg : cfg.args) collect(arg);
  for (const auto& [_, ev] : cfg.env) collect(ev);
  collect(cfg.cwd);
  return out;
}

std::vector<std::string> extractOwnedMcpCredentialRefs(std::string_view server_name,
                                                       const McpServerConfig& cfg) {
  const std::string prefix = makeMcpCredentialRef(server_name, "");
  std::vector<std::string> out;
  for (auto& ref : extractMcpServerCredentialRefs(cfg)) {
    if (ref.starts_with(prefix)) {
      out.push_back(std::move(ref));
    }
  }
  return out;
}

}  // namespace dsh::compat
