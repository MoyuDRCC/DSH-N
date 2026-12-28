#include "proto/mcp_config_importer_adapters.h"

#include "base/utf.h"

#include <nlohmann/json.hpp>

#include <cctype>
#include <map>
#include <set>
#include <sstream>

namespace dsh::proto::importer_detail {

namespace {

bool parseJsonObjectDoc(std::string_view raw_text, nlohmann::json& out_doc) {
  try {
    out_doc = nlohmann::json::parse(utf::stripUtf8Bom(raw_text));
  } catch (...) {
    return false;
  }
  return out_doc.is_object();
}

// 剥离行尾 TOML 注释并校验单行引号闭合性
bool stripTomlCommentChecked(std::string_view line, std::string& out) {
  bool in_dq = false;
  bool in_sq = false;
  bool escaped = false;
  for (size_t i = 0; i < line.size(); ++i) {
    const char c = line[i];
    if (in_dq) {
      if (escaped) escaped = false;
      else if (c == '\\') escaped = true;
      else if (c == '"') in_dq = false;
    } else if (in_sq) {
      if (c == '\'') in_sq = false;
    } else {
      if (c == '"') in_dq = true;
      else if (c == '\'') in_sq = true;
      else if (c == '#') {
        out = std::string(line.substr(0, i));
        return true;
      }
    }
  }
  out = std::string(line);
  return !in_dq && !in_sq;
}

bool parseTomlStringValue(std::string_view raw, std::string& out) {
  const std::string s = trimAsciiWhitespace(raw);
  if (s.size() < 2) return false;
  if (s.front() == '\'' && s.back() == '\'') {
    if (s.find('\'', 1) != s.size() - 1) return false;
    out = s.substr(1, s.size() - 2);
    return true;
  }
  if (s.front() == '"' && s.back() == '"') {
    out.clear();
    out.reserve(s.size() - 2);
    for (size_t i = 1; i + 1 < s.size(); ++i) {
      if (s[i] == '"') return false;
      if (s[i] == '\\') {
        if (i + 2 >= s.size()) return false;
        const char next = s[++i];
        switch (next) {
          case 'n': out.push_back('\n'); break;
          case 'r': out.push_back('\r'); break;
          case 't': out.push_back('\t'); break;
          case 'b': out.push_back('\b'); break;
          case 'f': out.push_back('\f'); break;
          case '\\': out.push_back('\\'); break;
          case '"': out.push_back('"'); break;
          default: out.push_back(next); break;
        }
      } else {
        out.push_back(s[i]);
      }
    }
    return true;
  }
  return false;
}

bool parseTomlStringArray(std::string_view raw, std::vector<std::string>& out) {
  const std::string s = trimAsciiWhitespace(raw);
  if (s.size() < 2 || s.front() != '[' || s.back() != ']') return false;
  out.clear();
  size_t i = 1;
  const size_t end = s.size() - 1;
  while (i < end) {
    while (i < end && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    if (i >= end) break;
    const char quote = s[i];
    if (quote != '"' && quote != '\'') return false;
    const size_t start = i++;
    bool esc = false;
    bool closed = false;
    while (i < end) {
      if (quote == '"' && esc) esc = false;
      else if (quote == '"' && s[i] == '\\') esc = true;
      else if (s[i] == quote) {
        ++i;
        closed = true;
        break;
      }
      ++i;
    }
    if (!closed) return false;
    std::string elem;
    if (!parseTomlStringValue(std::string_view(s).substr(start, i - start), elem)) return false;
    out.push_back(std::move(elem));
    while (i < end && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    if (i < end) {
      if (s[i] != ',') return false;
      ++i;
    }
  }
  return true;
}

bool splitTomlTablePath(std::string_view header, std::vector<std::string>& segs) {
  segs.clear();
  size_t i = 0;
  while (i < header.size()) {
    while (i < header.size() && std::isspace(static_cast<unsigned char>(header[i]))) ++i;
    if (i >= header.size()) break;
    if (header[i] == '"' || header[i] == '\'') {
      const char q = header[i];
      const size_t st = i++;
      bool esc = false;
      bool closed = false;
      while (i < header.size()) {
        if (q == '"' && esc) esc = false;
        else if (q == '"' && header[i] == '\\') esc = true;
        else if (header[i] == q) {
          ++i;
          closed = true;
          break;
        }
        ++i;
      }
      if (!closed) return false;
      std::string parsed;
      if (!parseTomlStringValue(header.substr(st, i - st), parsed)) return false;
      segs.push_back(std::move(parsed));
    } else {
      const size_t st = i;
      while (i < header.size() && header[i] != '.' &&
             !std::isspace(static_cast<unsigned char>(header[i]))) {
        const unsigned char c = static_cast<unsigned char>(header[i]);
        if (!std::isalnum(c) && c != '_' && c != '-') return false;
        ++i;
      }
      if (i == st) return false;
      segs.emplace_back(header.substr(st, i - st));
    }
    while (i < header.size() && std::isspace(static_cast<unsigned char>(header[i]))) ++i;
    if (i < header.size()) {
      if (header[i] != '.') return false;
      ++i;
      while (i < header.size() && std::isspace(static_cast<unsigned char>(header[i]))) ++i;
      if (i >= header.size()) return false;
    }
  }
  return !segs.empty();
}

int bracketDeltaOutsideQuotes(std::string_view text, char open_ch, char close_ch) noexcept {
  int depth = 0;
  bool in_q = false;
  char qch = 0;
  bool esc = false;
  for (char ch : text) {
    if (in_q) {
      if (qch == '"' && esc) esc = false;
      else if (qch == '"' && ch == '\\') esc = true;
      else if (ch == qch) in_q = false;
    } else {
      if (ch == '"' || ch == '\'') {
        in_q = true;
        qch = ch;
      } else if (ch == open_ch) {
        ++depth;
      } else if (ch == close_ch) {
        --depth;
      }
    }
  }
  return depth;
}

bool isCodexBundledAppEntry(std::string_view name, std::string_view command) {
  if (name != "node_repl" && name != "computer-use") return false;
  std::string lower;
  lower.reserve(command.size());
  for (unsigned char ch : command) lower.push_back(static_cast<char>(std::tolower(ch)));
  return lower.find("/chatgpt.app/") != std::string::npos ||
         lower.find("\\chatgpt\\") != std::string::npos ||
         lower.find("/chatgpt/") != std::string::npos ||
         lower.find("chatgpt.exe") != std::string::npos ||
         lower.find("\\codex\\") != std::string::npos ||
         lower.find("codex.exe") != std::string::npos ||
         (!command.starts_with("/") && lower.find(".app/") != std::string::npos);
}

struct RawCodexServer {
  std::string command;
  bool has_command = false;
  bool bad_command = false;
  std::vector<std::string> args;
  bool bad_args = false;
  std::string cwd;
  bool bad_cwd = false;
  std::string url;
  bool has_url = false;
  bool bad_url = false;
  bool disabled = false;
  bool bad_enabled = false;
  std::string environment_id;
  bool bad_environment_id = false;
  bool non_table_entry = false;
};

void applyCodexField(RawCodexServer& srv, std::string_view key, std::string_view val) {
  // 按字段独立记录类型错误（命中有效 command 不受无效 url 影响，命中有效 url 不受无效 args/cwd 影响）
  if (key == "command") {
    if (parseTomlStringValue(val, srv.command)) {
      srv.has_command = true;
      srv.bad_command = false;
    } else {
      srv.has_command = false;
      srv.bad_command = true;
    }
  } else if (key == "args") {
    srv.bad_args = !parseTomlStringArray(val, srv.args);
  } else if (key == "cwd") {
    srv.bad_cwd = !parseTomlStringValue(val, srv.cwd);
  } else if (key == "url") {
    if (parseTomlStringValue(val, srv.url)) {
      srv.has_url = true;
      srv.bad_url = false;
    } else {
      srv.has_url = false;
      srv.bad_url = true;
    }
  } else if (key == "enabled") {
    if (val == "false") {
      srv.disabled = true;
      srv.bad_enabled = false;
    } else if (val == "true") {
      srv.disabled = false;
      srv.bad_enabled = false;
    } else {
      srv.bad_enabled = true;
    }
  } else if (key == "environment_id") {
    srv.bad_environment_id = !parseTomlStringValue(val, srv.environment_id);
  }
}

// 解析 TOML 内联表 `{ key = val, ... }` 顶层键值对（支持引号键与嵌套数组/表）
template <typename Fn>
bool parseTomlInlineTableEntries(std::string_view raw, Fn&& on_entry) {
  const std::string s = trimAsciiWhitespace(raw);
  if (s.size() < 2 || s.front() != '{' || s.back() != '}') return false;
  size_t i = 1;
  const size_t end = s.size() - 1;
  while (i < end) {
    while (i < end && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    if (i >= end) break;
    const size_t k_start = i;
    bool in_q = false;
    char qch = 0;
    bool esc = false;
    while (i < end) {
      const char c = s[i];
      if (in_q) {
        if (qch == '"' && esc) esc = false;
        else if (qch == '"' && c == '\\') esc = true;
        else if (c == qch) in_q = false;
      } else if (c == '"' || c == '\'') {
        in_q = true;
        qch = c;
      } else if (c == '=') {
        break;
      }
      ++i;
    }
    if (i >= end || s[i] != '=') return false;
    std::string key = trimAsciiWhitespace(std::string_view(s).substr(k_start, i - k_start));
    if (key.empty()) return false;
    if (key.front() == '"' || key.front() == '\'') {
      std::string unq;
      if (!parseTomlStringValue(key, unq)) return false;
      key = std::move(unq);
    }
    ++i;  // skip '='
    const size_t v_start = i;
    int arr_depth = 0;
    int tbl_depth = 0;
    in_q = false;
    esc = false;
    while (i < end) {
      const char c = s[i];
      if (in_q) {
        if (qch == '"' && esc) esc = false;
        else if (qch == '"' && c == '\\') esc = true;
        else if (c == qch) in_q = false;
      } else if (c == '"' || c == '\'') {
        in_q = true;
        qch = c;
      } else if (c == '[') {
        ++arr_depth;
      } else if (c == ']') {
        --arr_depth;
      } else if (c == '{') {
        ++tbl_depth;
      } else if (c == '}') {
        --tbl_depth;
      } else if (c == ',' && arr_depth == 0 && tbl_depth == 0) {
        break;
      }
      ++i;
    }
    if (in_q || arr_depth != 0 || tbl_depth != 0) return false;
    const std::string val = trimAsciiWhitespace(std::string_view(s).substr(v_start, i - v_start));
    if (val.empty()) return false;
    if (!on_entry(std::move(key), std::string_view(val))) return false;
    if (i < end && s[i] == ',') ++i;
  }
  return true;
}

bool parseTomlInlineTableFields(std::string_view raw, RawCodexServer& srv) {
  return parseTomlInlineTableEntries(raw, [&](std::string key, std::string_view val) {
    applyCodexField(srv, key, val);
    return true;
  });
}

}  // namespace

std::string trimAsciiWhitespace(std::string_view sv) {
  size_t b = 0;
  while (b < sv.size() && std::isspace(static_cast<unsigned char>(sv[b]))) ++b;
  size_t e = sv.size();
  while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1]))) --e;
  return std::string(sv.substr(b, e - b));
}

ParseAdapterResult parseCodexTomlRaw(std::string_view raw_text) {
  ParseAdapterResult out;
  std::vector<std::string> order;
  std::map<std::string, RawCodexServer> servers;
  bool in_root_scope = true;
  bool in_root_mcp_servers_table = false;
  std::string current_server;
  bool in_subtable = false;
  bool in_multiline_dq = false;
  bool in_multiline_sq = false;

  std::istringstream iss{std::string(utf::stripUtf8Bom(raw_text))};
  std::string line;
  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (in_multiline_dq) {
      if (line.find("\"\"\"") != std::string::npos) in_multiline_dq = false;
      continue;
    }
    if (in_multiline_sq) {
      if (line.find("'''") != std::string::npos) in_multiline_sq = false;
      continue;
    }

    const std::string pre_trimmed = trimAsciiWhitespace(line);
    if (!pre_trimmed.empty() && pre_trimmed.front() != '#' && pre_trimmed.front() != '[') {
      if (const size_t eq = pre_trimmed.find('='); eq != std::string::npos) {
        const std::string val_part = trimAsciiWhitespace(std::string_view(pre_trimmed).substr(eq + 1));
        if (val_part.starts_with("\"\"\"")) {
          if (val_part.find("\"\"\"", 3) == std::string::npos) in_multiline_dq = true;
          continue;
        }
        if (val_part.starts_with("'''")) {
          if (val_part.find("'''", 3) == std::string::npos) in_multiline_sq = true;
          continue;
        }
      }
    }

    std::string no_comment;
    if (!stripTomlCommentChecked(line, no_comment)) {
      out.syntax_ok = false;
      return out;
    }
    std::string clean = trimAsciiWhitespace(no_comment);
    if (clean.empty()) continue;

    if (!clean.starts_with("[")) {
      // 增量累加新增行的括号深度，将多行数组/内联表解析严格约束在 O(L) 线性时间
      int sq_depth = bracketDeltaOutsideQuotes(clean, '[', ']');
      int cu_depth = bracketDeltaOutsideQuotes(clean, '{', '}');
      while (sq_depth > 0 || cu_depth > 0) {
        std::string more;
        if (!std::getline(iss, more)) {
          out.syntax_ok = false;
          return out;
        }
        if (!more.empty() && more.back() == '\r') more.pop_back();
        std::string more_clean;
        if (!stripTomlCommentChecked(more, more_clean)) {
          out.syntax_ok = false;
          return out;
        }
        const std::string mt = trimAsciiWhitespace(more_clean);
        if (!mt.empty()) {
          sq_depth += bracketDeltaOutsideQuotes(mt, '[', ']');
          cu_depth += bracketDeltaOutsideQuotes(mt, '{', '}');
          clean.push_back(' ');
          clean += mt;
        }
      }
    }

    if (clean.front() == '[') {
      if (clean.back() != ']') {
        out.syntax_ok = false;
        return out;
      }
      const bool array_table = (clean.size() >= 4 && clean[1] == '[' && clean[clean.size() - 2] == ']');
      const std::string_view inner = array_table
                                         ? std::string_view(clean).substr(2, clean.size() - 4)
                                         : std::string_view(clean).substr(1, clean.size() - 2);
      std::vector<std::string> segs;
      if (!splitTomlTablePath(inner, segs)) {
        out.syntax_ok = false;
        return out;
      }
      in_root_scope = false;
      in_root_mcp_servers_table = (!array_table && segs.size() == 1 && segs[0] == "mcp_servers");
      if (!array_table && segs.size() >= 2 && segs[0] == "mcp_servers" && !segs[1].empty()) {
        current_server = segs[1];
        in_subtable = (segs.size() > 2);
        if (!servers.contains(current_server)) {
          order.push_back(current_server);
          servers[current_server] = RawCodexServer{};
        }
      } else {
        current_server.clear();
        in_subtable = false;
      }
      continue;
    }

    const size_t eq = clean.find('=');
    if (eq == std::string::npos) {
      out.syntax_ok = false;
      return out;
    }
    std::string key = trimAsciiWhitespace(std::string_view(clean).substr(0, eq));
    if (key.empty()) {
      out.syntax_ok = false;
      return out;
    }
    if (key.front() == '"' || key.front() == '\'') {
      std::string unq;
      if (!parseTomlStringValue(key, unq)) {
        out.syntax_ok = false;
        return out;
      }
      key = std::move(unq);
    }
    const std::string val = trimAsciiWhitespace(std::string_view(clean).substr(eq + 1));
    if (val.empty()) {
      out.syntax_ok = false;
      return out;
    }

    if (in_root_scope && key == "mcp_servers") {
      if (!(val.starts_with("{") && val.ends_with("}"))) {
        out.syntax_ok = false;
        return out;
      }
      // 根作用域内联表形式：mcp_servers = { foo = { command = "npx" } }
      const bool ok_inline = parseTomlInlineTableEntries(
          val, [&](std::string srv_name, std::string_view srv_val) -> bool {
            if (!servers.contains(srv_name)) {
              order.push_back(srv_name);
              servers[srv_name] = RawCodexServer{};
            }
            if (srv_val.starts_with("{") && srv_val.ends_with("}")) {
              return parseTomlInlineTableFields(srv_val, servers[srv_name]);
            }
            servers[srv_name].non_table_entry = true;
            return true;
          });
      if (!ok_inline) {
        out.syntax_ok = false;
        return out;
      }
      continue;
    }

    if (in_root_mcp_servers_table) {
      if (!servers.contains(key)) {
        order.push_back(key);
        servers[key] = RawCodexServer{};
      }
      if (val.starts_with("{") && val.ends_with("}")) {
        if (!parseTomlInlineTableFields(val, servers[key])) {
          out.syntax_ok = false;
          return out;
        }
      } else {
        servers[key].non_table_entry = true;
      }
      continue;
    }

    if (!current_server.empty() && !in_subtable) {
      applyCodexField(servers[current_server], key, val);
    }
  }

  if (in_multiline_dq || in_multiline_sq) {
    out.syntax_ok = false;
    return out;
  }

  for (const auto& name : order) {
    const auto& raw = servers[name];
    FoundRawServer item;
    item.name = name;
    const bool non_local_env = !raw.environment_id.empty() && raw.environment_id != "local";

    if (raw.non_table_entry) {
      item.blocked = McpImportBlock{"entry", "mcp_servers." + name, {}};
    } else if (raw.has_command) {
      // 命中有效 command 按 stdio 解析，不校验无关 url
      const char* bad = raw.bad_args ? "args"
                        : (raw.bad_cwd ? "cwd"
                        : (raw.bad_environment_id ? "environment_id"
                        : (raw.bad_enabled ? "enabled" : nullptr)));
      if (bad != nullptr) {
        item.blocked = McpImportBlock{"entry", bad, {}};
      } else if (isCodexBundledAppEntry(name, raw.command)) {
        item.blocked = McpImportBlock{"app-entry", {}, {}};
      } else if (non_local_env) {
        item.blocked = McpImportBlock{"environment", raw.environment_id, {}};
      } else {
        item.disabled = raw.disabled;
        item.transport = "stdio";
        item.command = raw.command;
        item.args = raw.args;
        item.cwd = raw.cwd;
      }
    } else if (raw.has_url) {
      // 命中有效 url 按 streamable-http 解析，不校验无关 args/cwd
      const char* bad = raw.bad_command ? "command"
                        : (raw.bad_environment_id ? "environment_id"
                        : (raw.bad_enabled ? "enabled" : nullptr));
      if (bad != nullptr) {
        item.blocked = McpImportBlock{"entry", bad, {}};
      } else if (non_local_env) {
        item.blocked = McpImportBlock{"environment", raw.environment_id, {}};
      } else {
        item.disabled = raw.disabled;
        item.transport = "streamable-http";
        item.url = raw.url;
      }
    } else {
      const char* bad = raw.bad_command ? "command" : (raw.bad_url ? "url" : "command");
      item.blocked = McpImportBlock{"entry", bad, {}};
    }
    if (item.blocked.has_value()) item.disabled = false;
    out.servers.push_back(std::move(item));
  }
  return out;
}

// JSON 外部配置适配器共用的安全字段读取器（仅提取白名单标量与字符串数组，显式 null/异型记入首个错误字段）
template <typename Json>
struct JsonServerFieldsT {
  const Json& entry;
  std::string bad;

  std::optional<std::string> text(const char* key) {
    if (!entry.contains(key)) return std::nullopt;
    const auto& v = entry[key];
    if (!v.is_string()) {
      if (bad.empty()) bad = key;
      return std::nullopt;
    }
    return v.get<std::string>();
  }

  std::optional<bool> flag(const char* key) {
    if (!entry.contains(key)) return std::nullopt;
    const auto& v = entry[key];
    if (!v.is_boolean()) {
      if (bad.empty()) bad = key;
      return std::nullopt;
    }
    return v.get<bool>();
  }

  std::vector<std::string> list(const char* key) {
    std::vector<std::string> out;
    if (!entry.contains(key)) return out;
    const auto& v = entry[key];
    if (!v.is_array()) {
      if (bad.empty()) bad = key;
      return out;
    }
    out.reserve(v.size());
    for (const auto& elem : v) {
      if (!elem.is_string()) {
        if (bad.empty()) bad = key;
        return {};
      }
      out.push_back(elem.get<std::string>());
    }
    return out;
  }
};

using JsonServerFields = JsonServerFieldsT<nlohmann::json>;

ParseAdapterResult parseClaudeCodeJsonRaw(std::string_view raw_text) {
  ParseAdapterResult out;
  nlohmann::json doc;
  if (!parseJsonObjectDoc(raw_text, doc)) {
    out.syntax_ok = false;
    return out;
  }

  auto pushEntry = [&](const std::string& name, const nlohmann::json& entry,
                       const std::string& project, bool disabled) {
    FoundRawServer item;
    item.name = name;
    item.project_scope = project;
    item.disabled = disabled;

    if (!entry.is_object()) {
      item.disabled = false;
      item.blocked = McpImportBlock{"entry", "mcpServers." + name, {}};
      out.servers.push_back(std::move(item));
      return;
    }

    JsonServerFields fields{entry, {}};
    const std::string type = fields.text("type").value_or("stdio");
    if (!fields.bad.empty()) {
      item.blocked = McpImportBlock{"entry", fields.bad, {}};
    } else if (type == "stdio") {
      // stdio 条目仅校验 command 与 args，避免无关的 url: null 误判为类型错误
      auto command = fields.text("command");
      auto args = fields.list("args");
      if (!command.has_value() || !fields.bad.empty()) {
        const bool has_url_str = entry.contains("url") && entry["url"].is_string();
        item.blocked = McpImportBlock{
            "entry",
            !fields.bad.empty() ? fields.bad : (has_url_str ? std::string("type") : std::string("command")),
            {}};
      } else {
        item.transport = "stdio";
        item.command = std::move(*command);
        item.args = std::move(args);
        item.cwd = project;
      }
    } else if (type == "http" || type == "streamable-http") {
      auto url = fields.text("url");
      if (!url.has_value() || !fields.bad.empty()) {
        item.blocked = McpImportBlock{"entry", !fields.bad.empty() ? fields.bad : std::string("url"), {}};
      } else {
        item.transport = "streamable-http";
        item.url = std::move(*url);
      }
    } else {
      item.blocked = McpImportBlock{"transport", type, {}};
    }
    if (item.blocked.has_value()) item.disabled = false;
    out.servers.push_back(std::move(item));
  };

  if (doc.contains("mcpServers") && !doc["mcpServers"].is_null()) {
    if (!doc["mcpServers"].is_object()) {
      out.syntax_ok = false;
      return out;
    }
    for (const auto& [name, entry] : doc["mcpServers"].items()) {
      pushEntry(name, entry, {}, false);
    }
  }

  if (doc.contains("projects") && !doc["projects"].is_null()) {
    if (!doc["projects"].is_object()) {
      out.syntax_ok = false;
      return out;
    }
    for (const auto& [proj_dir, settings] : doc["projects"].items()) {
      if (settings.is_null()) continue;
      if (!settings.is_object()) {
        out.syntax_ok = false;
        return out;
      }
      std::set<std::string> disabled_set;
      if (settings.contains("disabledMcpServers") && settings["disabledMcpServers"].is_array()) {
        for (const auto& d : settings["disabledMcpServers"]) {
          if (d.is_string()) disabled_set.insert(d.get<std::string>());
        }
      }
      if (settings.contains("mcpServers") && !settings["mcpServers"].is_null()) {
        if (!settings["mcpServers"].is_object()) {
          out.syntax_ok = false;
          return out;
        }
        for (const auto& [name, entry] : settings["mcpServers"].items()) {
          pushEntry(name, entry, proj_dir, disabled_set.contains(name));
        }
      }
    }
  }
  return out;
}

ParseAdapterResult parseKimiCodeJsonRaw(std::string_view raw_text) {
  ParseAdapterResult out;
  nlohmann::json doc;
  if (!parseJsonObjectDoc(raw_text, doc)) {
    out.syntax_ok = false;
    return out;
  }
  if (!doc.contains("mcpServers") || doc["mcpServers"].is_null()) {
    return out;
  }
  if (!doc["mcpServers"].is_object()) {
    out.syntax_ok = false;
    return out;
  }

  // 仅读取 transport（不读 type），缺省按 command/url 推断，校验 local 执行器与环境
  for (const auto& [name, entry] : doc["mcpServers"].items()) {
    FoundRawServer item;
    item.name = name;
    if (!entry.is_object()) {
      item.blocked = McpImportBlock{"entry", "mcpServers." + name, {}};
      out.servers.push_back(std::move(item));
      continue;
    }

    JsonServerFields fields{entry, {}};
    std::optional<std::string> transport;
    if (entry.contains("transport")) {
      transport = fields.text("transport");
    } else if (entry.contains("command") && entry["command"].is_string()) {
      transport = "stdio";
    } else if (entry.contains("url") && entry["url"].is_string()) {
      transport = "http";
    }

    if (!transport.has_value()) {
      item.blocked = McpImportBlock{"entry", !fields.bad.empty() ? fields.bad : std::string("command"), {}};
    } else if (*transport == "stdio") {
      auto command = fields.text("command");
      auto args = fields.list("args");
      auto cwd = fields.text("cwd").value_or("");
      const bool disabled = (fields.flag("enabled") == false);
      const std::string executor = fields.text("executor").value_or("local");
      const std::string env_id = fields.text("environment_id").value_or("local");
      if (!command.has_value() || !fields.bad.empty()) {
        item.blocked = McpImportBlock{"entry", !fields.bad.empty() ? fields.bad : std::string("command"), {}};
      } else if (executor != "local") {
        item.blocked = McpImportBlock{"entry", "executor", {}};
      } else if (env_id != "local") {
        item.blocked = McpImportBlock{"environment", env_id, {}};
      } else {
        item.disabled = disabled;
        item.transport = "stdio";
        item.command = std::move(*command);
        item.args = std::move(args);
        item.cwd = std::move(cwd);
      }
    } else if (*transport == "http") {
      auto url = fields.text("url");
      const bool disabled = (fields.flag("enabled") == false);
      if (!url.has_value() || !fields.bad.empty()) {
        item.blocked = McpImportBlock{"entry", !fields.bad.empty() ? fields.bad : std::string("url"), {}};
      } else {
        item.disabled = disabled;
        item.transport = "streamable-http";
        item.url = std::move(*url);
      }
    } else {
      item.blocked = McpImportBlock{"transport", *transport, {}};
    }

    if (item.blocked.has_value()) item.disabled = false;
    out.servers.push_back(std::move(item));
  }
  return out;
}

ParseAdapterResult parseZCodeJsonRaw(std::string_view raw_text) {
  ParseAdapterResult out;
  nlohmann::json doc;
  if (!parseJsonObjectDoc(raw_text, doc)) {
    out.syntax_ok = false;
    return out;
  }
  if (!doc.contains("mcp") || doc["mcp"].is_null()) {
    return out;
  }
  if (!doc["mcp"].is_object()) {
    out.syntax_ok = false;
    return out;
  }
  const auto& mcp_obj = doc["mcp"];
  if (!mcp_obj.contains("servers") || mcp_obj["servers"].is_null()) {
    return out;
  }
  if (!mcp_obj["servers"].is_object()) {
    out.syntax_ok = false;
    return out;
  }

  // 兼容 http / remote / streamableHttp 远端类型与 enabled / enable 开关
  for (const auto& [name, entry] : mcp_obj["servers"].items()) {
    FoundRawServer item;
    item.name = name;
    if (!entry.is_object()) {
      item.blocked = McpImportBlock{"entry", "mcp.servers." + name, {}};
      out.servers.push_back(std::move(item));
      continue;
    }

    JsonServerFields fields{entry, {}};
    std::optional<std::string> type;
    if (entry.contains("type") && !entry["type"].is_null()) {
      type = fields.text("type");
    } else if (entry.contains("command") && entry["command"].is_string()) {
      type = "stdio";
    } else if (entry.contains("url") && entry["url"].is_string()) {
      type = "http";
    }
    // 两侧布尔标志均先求值校验类型，避免短路漏检非布尔的 enable 字段
    const auto enabled_flag = fields.flag("enabled");
    const auto enable_flag = fields.flag("enable");
    const bool disabled = (enabled_flag == false) || (enable_flag == false);

    if (!type.has_value()) {
      item.blocked = McpImportBlock{"entry", !fields.bad.empty() ? fields.bad : std::string("command"), {}};
    } else if (*type == "stdio") {
      auto command = fields.text("command");
      auto args = fields.list("args");
      auto cwd = fields.text("cwd").value_or("");
      if (!command.has_value() || !fields.bad.empty()) {
        item.blocked = McpImportBlock{"entry", !fields.bad.empty() ? fields.bad : std::string("command"), {}};
      } else {
        item.disabled = disabled;
        item.transport = "stdio";
        item.command = std::move(*command);
        item.args = std::move(args);
        item.cwd = std::move(cwd);
      }
    } else if (*type == "http" || *type == "remote" || *type == "streamableHttp") {
      auto url = fields.text("url");
      if (!url.has_value() || !fields.bad.empty()) {
        item.blocked = McpImportBlock{"entry", !fields.bad.empty() ? fields.bad : std::string("url"), {}};
      } else {
        item.disabled = disabled;
        item.transport = "streamable-http";
        item.url = std::move(*url);
      }
    } else {
      item.blocked = McpImportBlock{"transport", *type, {}};
    }

    if (item.blocked.has_value()) item.disabled = false;
    out.servers.push_back(std::move(item));
  }
  return out;
}

ParseAdapterResult parseAntigravityJsonRaw(std::string_view raw_text) {
  ParseAdapterResult out;
  const std::string text(utf::stripUtf8Bom(raw_text));
  // Antigravity 创建空文件；仅含空白（含 BOM）时视为合法的 0 项配置
  if (trimAsciiWhitespace(text).empty()) return out;

  nlohmann::ordered_json doc;
  try {
    doc = nlohmann::ordered_json::parse(text);
  } catch (...) {
    out.syntax_ok = false;
    return out;
  }
  if (!doc.is_object()) {
    out.syntax_ok = false;
    return out;
  }
  if (!doc.contains("mcpServers") || doc["mcpServers"].is_null()) return out;
  const auto& servers = doc["mcpServers"];
  if (!servers.is_object()) {
    out.syntax_ok = false;
    return out;
  }

  // 保持文件中的条目顺序；command 优先于 URL，url 优先于 serverUrl，disabled 最先读取
  for (const auto& [name, entry] : servers.items()) {
    FoundRawServer item;
    item.name = name;
    if (!entry.is_object()) {
      item.blocked = McpImportBlock{"entry", "mcpServers." + name, {}};
      out.servers.push_back(std::move(item));
      continue;
    }

    JsonServerFieldsT<nlohmann::ordered_json> fields{entry, {}};
    item.disabled = fields.flag("disabled") == true;
    auto command = fields.text("command");
    if (command.has_value()) {
      auto args = fields.list("args");
      auto cwd = fields.text("cwd").value_or("");
      if (!fields.bad.empty()) {
        item.blocked = McpImportBlock{"entry", fields.bad, {}};
      } else {
        item.transport = "stdio";
        item.command = std::move(*command);
        item.args = std::move(args);
        item.cwd = std::move(cwd);
      }
    } else {
      auto url = fields.text("url");
      if (!url.has_value()) url = fields.text("serverUrl");
      if (!url.has_value() || !fields.bad.empty()) {
        item.blocked = McpImportBlock{"entry", !fields.bad.empty() ? fields.bad : std::string("command"), {}};
      } else {
        item.transport = "streamable-http";
        item.url = std::move(*url);
      }
    }
    if (item.blocked.has_value()) item.disabled = false;
    out.servers.push_back(std::move(item));
  }
  return out;
}

}  // namespace dsh::proto::importer_detail
