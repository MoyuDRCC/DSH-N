#include "compat/cordis_mcp_patch.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/cordis_yaml_utils.h"
#include "compat/credentials.h"
#include "compat/locks.h"
#include "compat/paths.h"

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <tuple>
#include <unordered_map>

namespace dsh::compat {

namespace {

constexpr const char* kDefaultCordisPatchHeader[] = {
    "# Your patch layer for this dsh profile, applied after every bundle layer:",
    "# a top-level YAML array of loader patch entries (id-targeted config",
    "# overrides, disables, and insert lists; `!!js` expressions allowed).",
};
constexpr std::string_view kDefaultMcpRowModule = "@deepseek-ai/dsh-mcp-manager/server";

struct LineRange {
  size_t begin = 0;
  size_t end = 0;
};

bool isMcpServerRowModule(std::string_view mod) noexcept {
  return mod.find("dsh-mcp-manager/server") != std::string_view::npos ||
         mod.find("dsh-mcp-client") != std::string_view::npos;
}

int64_t parsePositiveInt64(std::string_view s) {
  if (s.empty()) return -1;
  char* end = nullptr;
  const long long v = std::strtoll(std::string(s).c_str(), &end, 10);
  return (end && *end == '\0' && v > 0) ? static_cast<int64_t>(v) : -1;
}

std::vector<std::string> splitWhitespace(std::string_view s) {
  std::vector<std::string> out;
  for (size_t i = 0; i < s.size();) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    const size_t start = i;
    while (i < s.size() && s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n') ++i;
    if (i > start) out.emplace_back(s.substr(start, i - start));
  }
  return out;
}

// 剥离引号外行尾 `#` 注释，避免将注释中的 `!!js` 误判为 JS 表达式
std::string_view stripCommentOutsideQuotes(std::string_view line) noexcept {
  bool in_dq = false;
  bool in_sq = false;
  for (size_t i = 0; i < line.size(); ++i) {
    const char c = line[i];
    if (in_dq) {
      if (c == '\\' && i + 1 < line.size()) ++i;
      else if (c == '"') in_dq = false;
    } else if (in_sq) {
      if (c == '\'' && i + 1 < line.size() && line[i + 1] == '\'') ++i;
      else if (c == '\'') in_sq = false;
    } else if (c == '"') {
      in_dq = true;
    } else if (c == '\'') {
      in_sq = true;
    } else if (c == '#' && (i == 0 || line[i - 1] == ' ' || line[i - 1] == '\t')) {
      return line.substr(0, i);
    }
  }
  return line;
}

bool lineContainsJsExpr(std::string_view line) {
  const std::string_view code = stripCommentOutsideQuotes(line);
  if (code.find("!!js") != std::string_view::npos ||
      code.find("tag:yaml.org,2002:js") != std::string_view::npos) {
    return true;
  }
  std::string t = yaml::trim(code);
  if (t.starts_with("- ")) t = yaml::trim(std::string_view(t).substr(2));
  std::string k, v;
  return yaml::splitKeyValue(t, k, v) && k == "__jsExpr";
}

bool sliceContainsJsExpr(const std::vector<std::string>& lines, size_t begin, size_t end) {
  for (size_t i = begin; i < end && i < lines.size(); ++i) {
    if (lineContainsJsExpr(lines[i])) return true;
  }
  return false;
}

// 按引号外逗号拆分单行内联 YAML 容器（数组/映射）内部元素
std::vector<std::string> splitInlineYamlTokens(std::string_view raw, char open_ch, char close_ch) {
  std::vector<std::string> out;
  const std::string trimmed = yaml::trim(raw);
  if (trimmed.size() < 2 || trimmed.front() != open_ch || trimmed.back() != close_ch) return out;
  const std::string_view inner(trimmed.data() + 1, trimmed.size() - 2);
  size_t pos = 0;
  bool in_dq = false;
  bool in_sq = false;
  for (size_t i = 0; i <= inner.size(); ++i) {
    if (i < inner.size()) {
      const char c = inner[i];
      if (in_dq) {
        if (c == '\\' && i + 1 < inner.size()) ++i;
        else if (c == '"') in_dq = false;
        continue;
      }
      if (in_sq) {
        if (c == '\'' && i + 1 < inner.size() && inner[i + 1] == '\'') ++i;
        else if (c == '\'') in_sq = false;
        continue;
      }
      if (c == '"') { in_dq = true; continue; }
      if (c == '\'') { in_sq = true; continue; }
      if (c != ',') continue;
    }
    if (std::string item = yaml::trim(inner.substr(pos, i - pos)); !item.empty()) {
      out.push_back(std::move(item));
    }
    pos = i + 1;
  }
  return out;
}

std::vector<std::string> parseInlineYamlArray(std::string_view raw) {
  std::vector<std::string> out;
  for (const auto& tok : splitInlineYamlTokens(raw, '[', ']')) out.push_back(yaml::unquote(tok));
  return out;
}

std::vector<std::pair<std::string, std::string>> parseInlineYamlMap(std::string_view raw) {
  std::vector<std::pair<std::string, std::string>> out;
  for (const auto& tok : splitInlineYamlTokens(raw, '{', '}')) {
    std::string mk, mv;
    if (yaml::splitKeyValue(tok, mk, mv)) out.emplace_back(std::move(mk), std::move(mv));
  }
  return out;
}

std::string joinLines(const std::vector<std::string>& lines, size_t begin, size_t end) {
  std::string out;
  for (size_t i = begin; i < end && i < lines.size(); ++i) {
    if (i > begin) out.push_back('\n');
    out.append(lines[i]);
  }
  return out;
}

std::vector<std::string> splitLines(std::string_view text) {
  std::vector<std::string> out;
  for (size_t pos = 0; pos < text.size();) {
    size_t end = text.find('\n', pos);
    if (end == std::string_view::npos) end = text.size();
    std::string ln(text.substr(pos, end - pos));
    if (!ln.empty() && ln.back() == '\r') ln.pop_back();
    out.push_back(std::move(ln));
    pos = end + 1;
  }
  return out;
}

bool readPatchFileLines(const std::filesystem::path& path,
                        std::vector<std::string>& out_lines,
                        bool* out_uses_crlf = nullptr,
                        bool* out_existed = nullptr) {
  out_lines.clear();
  if (out_uses_crlf) *out_uses_crlf = false;
  if (out_existed) *out_existed = false;

  std::error_code ec;
  if (path.empty() || !std::filesystem::is_regular_file(toNativeLongPath(path), ec) || ec) return true;
  std::ifstream in(toNativeLongPath(path), std::ios::binary);
  if (!in.is_open()) return false;
  std::ostringstream ss;
  ss << in.rdbuf();
  std::string raw = ss.str();
  // 剥离前导 UTF-8 BOM，确保首行顶层列表项可被准确识别
  utf::stripUtf8BomInPlace(raw);
  if (out_existed) *out_existed = true;
  if (out_uses_crlf) *out_uses_crlf = (raw.find("\r\n") != std::string::npos);
  if (!raw.empty()) out_lines = splitLines(raw);
  return true;
}

std::vector<LineRange> splitTopLevelItems(const std::vector<std::string>& lines) {
  std::vector<LineRange> items;
  for (size_t i = 0; i < lines.size(); ++i) {
    if (yaml::leadingSpaces(lines[i]) != 0) continue;
    const std::string t = yaml::trim(lines[i]);
    if (t.starts_with("- ") || t == "-") {
      if (!items.empty()) items.back().end = i;
      items.push_back({i, lines.size()});
    }
  }
  return items;
}

// 收缩切片末尾归属后续兄弟项的空行与同级注释，确保删除项时不损文件注释
size_t trimTrailingSiblingTrivia(const std::vector<std::string>& lines, size_t begin, size_t end, int sibling_indent) {
  size_t e = end;
  while (e > begin + 1) {
    const std::string t = yaml::trim(lines[e - 1]);
    if (t.empty() || (t.front() == '#' && yaml::leadingSpaces(lines[e - 1]) <= sibling_indent)) --e;
    else break;
  }
  return e;
}

// 按统一缩进层级切分映射块下的直接子键行区间（供 config / oauth / 官方连接器配置段复用）
std::vector<LineRange> splitBlockFields(const std::vector<std::string>& lines,
                                        size_t begin,
                                        size_t end,
                                        int parent_indent,
                                        bool skip_js_lines,
                                        int& out_field_indent) {
  std::vector<LineRange> fields;
  out_field_indent = -1;
  for (size_t i = begin; i < end; ++i) {
    const std::string t = yaml::trim(lines[i]);
    if (t.empty() || t.front() == '#') continue;
    if (skip_js_lines && lineContainsJsExpr(lines[i])) continue;
    const int ind = yaml::leadingSpaces(lines[i]);
    if (ind <= parent_indent) {
      if (!fields.empty()) fields.back().end = i;
      break;
    }
    if (out_field_indent < 0) out_field_indent = ind;
    if (ind == out_field_indent && !t.starts_with("- ")) {
      if (!fields.empty()) fields.back().end = i;
      fields.push_back({i, end});
    }
  }
  for (auto& f : fields) {
    f.end = trimTrailingSiblingTrivia(lines, f.begin, f.end, out_field_indent);
  }
  return fields;
}

struct MappingHeader {
  std::string id;
  std::string name;
  bool has_disabled = false;
  bool disabled_val = false;
  bool disabled_has_js = false;
  bool has_insert = false;
  bool has_config = false;
  bool config_empty = false;
  size_t config_begin = 0;
  size_t config_end = 0;
};

MappingHeader parseMappingHeader(const std::vector<std::string>& lines,
                                 size_t begin,
                                 size_t end,
                                 int item_indent) {
  MappingHeader h;
  if (begin >= end || begin >= lines.size()) return h;
  const int child_indent = item_indent + 2;
  bool config_closed = false;

  auto handleKv = [&](size_t idx, std::string_view raw_kv) {
    std::string k, v;
    if (!yaml::splitKeyValue(raw_kv, k, v)) return;
    if (k == "id") h.id = v;
    else if (k == "name") h.name = v;
    else if (k == "insert") h.has_insert = true;
    else if (k == "disabled") {
      h.has_disabled = true;
      if (lineContainsJsExpr(lines[idx])) h.disabled_has_js = true;
      else if (v == "true" || v == "false") h.disabled_val = (v == "true");
    } else if (k == "config") {
      h.has_config = true;
      h.config_begin = idx;
      h.config_end = end;
      h.config_empty = (v == "{}");
      config_closed = false;
    }
  };

  const std::string first_t = yaml::trim(lines[begin]);
  if (first_t.starts_with("- ")) handleKv(begin, yaml::trim(std::string_view(first_t).substr(2)));
  for (size_t i = begin + 1; i < end; ++i) {
    const std::string t = yaml::trim(lines[i]);
    if (t.empty() || t.front() == '#') continue;
    if (yaml::leadingSpaces(lines[i]) == child_indent && !t.starts_with("- ")) {
      if (h.has_config && !config_closed) {
        h.config_end = i;
        config_closed = true;
      }
      handleKv(i, t);
    }
  }
  return h;
}

void resetMcpConfigFields(McpServerConfig& cfg) {
  std::string row_id = std::move(cfg.cordis_row_id);
  std::string mod_name = std::move(cfg.cordis_module_name);
  const bool disabled = cfg.disabled;
  const bool inherited = cfg.inherited;
  cfg = McpServerConfig{};
  cfg.cordis_row_id = std::move(row_id);
  cfg.cordis_module_name = std::move(mod_name);
  cfg.disabled = disabled;
  cfg.inherited = inherited;
}

// 解析 MCP 行或顶层 override 的 config: 子块，原样保留未知子块（含 oauth 额外键）并剔除非法 enabled 键
void parseMcpConfigBlock(const std::vector<std::string>& lines,
                         size_t cfg_begin,
                         size_t cfg_end,
                         bool config_empty,
                         McpServerConfig& cfg) {
  resetMcpConfigFields(cfg);
  if (config_empty || cfg_begin + 1 >= cfg_end) return;

  const int cfg_indent = yaml::leadingSpaces(lines[cfg_begin]);
  int field_indent = -1;
  const auto fields = splitBlockFields(lines, cfg_begin + 1, cfg_end, cfg_indent, false, field_indent);
  if (field_indent < 0) return;

  std::vector<std::string> preserved_oauth_children;
  for (const auto& f : fields) {
    std::string k, v;
    if (!yaml::splitKeyValue(yaml::trim(lines[f.begin]), k, v)) continue;

    if (k == "serverName") cfg.name = v;
    else if (k == "transport") cfg.transport = v;
    else if (k == "command") cfg.command = v;
    else if (k == "cwd") cfg.cwd = v;
    else if (k == "url") cfg.url = v;
    else if (k == "toolLoading" && !v.empty()) cfg.tool_loading = v;
    else if (k == "toolCallTimeoutMs") {
      if (const int64_t ms = parsePositiveInt64(v); ms > 0) cfg.tool_call_timeout_ms = ms;
    } else if (k == "enabled") {
      continue;  // 剔除行配置中非法的 enabled 键
    } else if (k == "args") {
      if (v.size() >= 2 && v.front() == '[' && v.back() == ']') {
        cfg.args = parseInlineYamlArray(v);
      } else {
        for (size_t i = f.begin + 1; i < f.end; ++i) {
          const std::string lt = yaml::trim(lines[i]);
          if (lt.starts_with("- ")) cfg.args.push_back(yaml::unquote(std::string_view(lt).substr(2)));
        }
      }
    } else if (k == "env" || k == "headers") {
      auto& dst = (k == "env") ? cfg.env : cfg.headers;
      const std::string_view raw_code = stripCommentOutsideQuotes(lines[f.begin]);
      const size_t colon = raw_code.find(':');
      const std::string inline_val =
          (colon != std::string_view::npos) ? yaml::trim(raw_code.substr(colon + 1)) : std::string{};
      if (inline_val.size() >= 2 && inline_val.front() == '{' && inline_val.back() == '}') {
        for (auto& kv : parseInlineYamlMap(inline_val)) dst.push_back(std::move(kv));
      } else if (v != "{}") {
        int map_ind = -1;
        for (const auto& mf : splitBlockFields(lines, f.begin + 1, f.end, field_indent, false, map_ind)) {
          std::string mk, mv;
          if (yaml::splitKeyValue(yaml::trim(lines[mf.begin]), mk, mv)) dst.emplace_back(std::move(mk), std::move(mv));
        }
      }
    } else if (k == "oauth") {
      cfg.auth_mode = "oauth";
      if (v != "{}") {
        int oa_ind = -1;
        for (const auto& of : splitBlockFields(lines, f.begin + 1, f.end, field_indent, false, oa_ind)) {
          std::string ok, ov;
          if (!yaml::splitKeyValue(yaml::trim(lines[of.begin]), ok, ov)) continue;
          if (ok == "credentialKey" && !ov.empty()) cfg.oauth_credential_key = ov;
          else if (ok == "clientId") cfg.oauth_client_id = ov;
          else if (ok == "scope") cfg.oauth_scopes = splitWhitespace(ov);
          else {
            std::vector<std::string> sub(lines.begin() + static_cast<std::ptrdiff_t>(of.begin),
                                         lines.begin() + static_cast<std::ptrdiff_t>(of.end));
            yaml::reindentAppend(preserved_oauth_children, sub, 2 - oa_ind);
          }
        }
      }
    } else {
      std::vector<std::string> sub(lines.begin() + static_cast<std::ptrdiff_t>(f.begin),
                                   lines.begin() + static_cast<std::ptrdiff_t>(f.end));
      yaml::reindentAppend(cfg.preserved_yaml_lines, sub, -field_indent);
    }
  }

  if (!preserved_oauth_children.empty()) {
    cfg.preserved_yaml_lines.push_back("oauth:");
    for (auto& ol : preserved_oauth_children) cfg.preserved_yaml_lines.push_back(std::move(ol));
  }
}

void finalizeRowEditability(McpServerConfig& row,
                            bool has_js_expr,
                            bool has_config,
                            const std::string& raw_block) {
  row.uneditable = !(!has_js_expr && has_config && !row.name.empty() &&
                     (row.transport == "stdio" || row.transport == "streamable-http"));
  if (row.uneditable) {
    if (row.name.empty()) row.name = row.cordis_row_id;
    row.raw_uneditable_block = raw_block;
  } else {
    row.raw_uneditable_block.clear();
  }
}

struct InsertEntrySpan {
  size_t begin = 0;
  size_t end = 0;
  int indent = 4;
  bool is_mcp = false;
  std::string row_id;
};

struct InsertBlockScan {
  int entry_indent = 4;
  size_t first_entry_line = 0;
  std::vector<InsertEntrySpan> entries;
};

InsertBlockScan scanInsertBlock(const std::vector<std::string>& lines,
                                size_t blk_begin,
                                size_t blk_end,
                                std::string_view synthetic_prefix,
                                size_t& synthetic_counter) {
  InsertBlockScan scan;
  scan.first_entry_line = blk_end;
  int detected = -1;
  for (size_t i = blk_begin + 1; i < blk_end; ++i) {
    const std::string t = yaml::trim(lines[i]);
    if (t.empty() || t.front() == '#') continue;
    const int ind = yaml::leadingSpaces(lines[i]);
    if (t.starts_with("- ") && (detected < 0 || ind == detected)) {
      if (detected < 0) {
        detected = ind;
        scan.first_entry_line = i;
      }
      if (!scan.entries.empty()) {
        scan.entries.back().end = trimTrailingSiblingTrivia(lines, scan.entries.back().begin, i, detected);
      }
      scan.entries.push_back({i, blk_end, detected, false, {}});
    }
  }
  if (!scan.entries.empty()) {
    scan.entries.back().end = trimTrailingSiblingTrivia(lines, scan.entries.back().begin, blk_end, detected);
  }
  scan.entry_indent = detected >= 0 ? detected : 4;

  for (auto& e : scan.entries) {
    const auto hdr = parseMappingHeader(lines, e.begin, e.end, e.indent);
    if (!isMcpServerRowModule(hdr.name)) continue;
    e.is_mcp = true;
    if (!hdr.id.empty()) {
      e.row_id = hdr.id;
    } else {
      McpServerConfig probe;
      if (hdr.has_config) parseMcpConfigBlock(lines, hdr.config_begin, hdr.config_end, hdr.config_empty, probe);
      e.row_id = !probe.name.empty() ? ("mcp-server-" + probe.name)
                                     : (std::string(synthetic_prefix) + std::to_string(++synthetic_counter));
    }
  }
  return scan;
}

void upsertRowById(std::vector<McpServerConfig>& rows, McpServerConfig row) {
  for (auto& existing : rows) {
    if (existing.cordis_row_id == row.cordis_row_id) {
      existing = std::move(row);
      return;
    }
  }
  rows.push_back(std::move(row));
}

McpServerConfig* findRowById(std::vector<McpServerConfig>& rows, std::string_view row_id) {
  for (auto& row : rows) {
    if (row.cordis_row_id == row_id) return &row;
  }
  return nullptr;
}

// 顺序读取单个 patch 文件：- insert: 创建/替换行，后续顶层 - id: 叠加 disabled 与 config override
void applyPatchFileToMcpRows(const std::vector<std::string>& lines,
                             bool mark_inherited,
                             std::vector<McpServerConfig>& rows) {
  size_t synthetic_counter = 0;
  for (const auto& item : splitTopLevelItems(lines)) {
    const size_t clean_end = trimTrailingSiblingTrivia(lines, item.begin, item.end, 0);
    const auto hdr = parseMappingHeader(lines, item.begin, clean_end, 0);

    if (hdr.has_insert) {
      const std::string_view prefix = mark_inherited ? "home-mcp-row-" : "desktop-mcp-row-";
      const auto scan = scanInsertBlock(lines, item.begin, clean_end, prefix, synthetic_counter);
      for (const auto& e : scan.entries) {
        if (!e.is_mcp) continue;
        const auto ehdr = parseMappingHeader(lines, e.begin, e.end, e.indent);
        McpServerConfig row;
        row.cordis_row_id = e.row_id;
        row.cordis_module_name = ehdr.name;
        row.inherited = mark_inherited;
        row.disabled = ehdr.has_disabled ? ehdr.disabled_val : false;
        if (ehdr.has_config) parseMcpConfigBlock(lines, ehdr.config_begin, ehdr.config_end, ehdr.config_empty, row);
        const bool has_js = ehdr.disabled_has_js || sliceContainsJsExpr(lines, e.begin, e.end);
        finalizeRowEditability(row, has_js, ehdr.has_config, joinLines(lines, e.begin, e.end));
        upsertRowById(rows, std::move(row));
      }
      continue;
    }

    if (hdr.id.empty()) continue;
    McpServerConfig* target = findRowById(rows, hdr.id);
    if (!target) continue;
    if (!hdr.name.empty() && !isMcpServerRowModule(hdr.name) && hdr.name != target->cordis_module_name) continue;

    if (hdr.has_disabled) {
      if (hdr.disabled_has_js) {
        target->uneditable = true;
        target->raw_uneditable_block = joinLines(lines, item.begin, clean_end);
      } else {
        target->disabled = hdr.disabled_val;
      }
    }
    if (hdr.has_config) {
      parseMcpConfigBlock(lines, hdr.config_begin, hdr.config_end, hdr.config_empty, *target);
      const bool has_js = hdr.disabled_has_js || sliceContainsJsExpr(lines, item.begin, clean_end);
      finalizeRowEditability(*target, has_js, true, joinLines(lines, item.begin, clean_end));
    }
  }
}

bool sameMcpConfigFields(const McpServerConfig& a, const McpServerConfig& b) {
  return std::tie(a.name, a.transport, a.command, a.args, a.cwd, a.url, a.env, a.headers,
                  a.auth_mode, a.oauth_credential_key, a.oauth_client_id, a.oauth_scopes,
                  a.tool_call_timeout_ms, a.tool_loading, a.uneditable,
                  a.preserved_yaml_lines, a.raw_uneditable_block) ==
         std::tie(b.name, b.transport, b.command, b.args, b.cwd, b.url, b.env, b.headers,
                  b.auth_mode, b.oauth_credential_key, b.oauth_client_id, b.oauth_scopes,
                  b.tool_call_timeout_ms, b.tool_loading, b.uneditable,
                  b.preserved_yaml_lines, b.raw_uneditable_block);
}

bool sameMcpRow(const McpServerConfig& a, const McpServerConfig& b) {
  return a.cordis_row_id == b.cordis_row_id && a.cordis_module_name == b.cordis_module_name &&
         a.disabled == b.disabled && a.inherited == b.inherited && sameMcpConfigFields(a, b);
}

void splitPreservedYaml(const std::vector<std::string>& preserved,
                        std::vector<std::string>& out_oauth_children,
                        std::vector<std::string>& out_other_lines) {
  bool in_oauth = false;
  for (const auto& ln : preserved) {
    const int ind = yaml::leadingSpaces(ln);
    const std::string t = yaml::trim(ln);
    if (ind == 0 && !t.empty()) {
      in_oauth = (t == "oauth:");
      if (in_oauth) continue;
      std::string k, v;
      if (yaml::splitKeyValue(t, k, v) && k == "enabled") continue;
      out_other_lines.push_back(ln);
    } else if (in_oauth) {
      out_oauth_children.push_back(ln);
    } else {
      out_other_lines.push_back(ln);
    }
  }
}

void appendMcpConfigYaml(std::vector<std::string>& out, int ci, const McpServerConfig& s) {
  std::string wire = s.transport.empty() ? (s.command.empty() ? "streamable-http" : "stdio") : s.transport;
  if (wire == "http") wire = "streamable-http";

  std::vector<std::string> oauth_extra;
  std::vector<std::string> other_preserved;
  splitPreservedYaml(s.preserved_yaml_lines, oauth_extra, other_preserved);

  const std::string pad = yaml::indentStr(ci);
  const std::string sub = yaml::indentStr(ci + 2);
  out.push_back(pad + "serverName: " + yaml::formatScalar(s.name));
  out.push_back(pad + "transport: " + yaml::formatScalar(wire));
  if (wire == "stdio") {
    if (!s.command.empty()) out.push_back(pad + "command: " + yaml::formatScalar(s.command));
    if (!s.args.empty()) {
      out.push_back(pad + "args:");
      for (const auto& a : s.args) out.push_back(sub + "- " + yaml::formatScalar(a));
    }
    if (!s.cwd.empty()) out.push_back(pad + "cwd: " + yaml::formatScalar(s.cwd));
    if (!s.env.empty()) {
      out.push_back(pad + "env:");
      for (const auto& [ek, ev] : s.env) {
        if (!ek.empty()) out.push_back(sub + yaml::formatKey(ek) + ": " + yaml::formatScalar(ev));
      }
    }
  } else {
    if (!s.url.empty()) out.push_back(pad + "url: " + yaml::formatScalar(s.url));
    if (!s.headers.empty()) {
      out.push_back(pad + "headers:");
      for (const auto& [hk, hv] : s.headers) {
        if (!hk.empty()) out.push_back(sub + yaml::formatKey(hk) + ": " + yaml::formatScalar(hv));
      }
    }
    if (s.auth_mode == "oauth") {
      const std::string cred_key =
          !s.oauth_credential_key.empty()
              ? s.oauth_credential_key
              : ("mcp-client/" + CredentialStore::normalizeCredentialKeySegment(s.name));
      out.push_back(pad + "oauth:");
      out.push_back(sub + "credentialKey: " + yaml::formatScalar(cred_key));
      if (!s.oauth_client_id.empty()) out.push_back(sub + "clientId: " + yaml::formatScalar(s.oauth_client_id));
      if (!s.oauth_scopes.empty()) {
        std::string joined;
        for (size_t i = 0; i < s.oauth_scopes.size(); ++i) {
          if (i > 0) joined.push_back(' ');
          joined.append(s.oauth_scopes[i]);
        }
        out.push_back(sub + "scope: " + yaml::formatScalar(joined));
      }
      yaml::reindentAppend(out, oauth_extra, ci);
    }
  }

  if (!s.tool_loading.empty() && s.tool_loading != "eager") {
    out.push_back(pad + "toolLoading: " + yaml::formatScalar(s.tool_loading));
  }
  if (s.tool_call_timeout_ms > 0 && s.tool_call_timeout_ms != 60'000) {
    out.push_back(pad + "toolCallTimeoutMs: " + std::to_string(s.tool_call_timeout_ms));
  }
  if (!other_preserved.empty()) yaml::reindentAppend(out, other_preserved, ci);
}

void appendMcpInsertEntry(std::vector<std::string>& out, int entry_indent, const McpServerConfig& s) {
  if (s.uneditable && !s.raw_uneditable_block.empty()) {
    const auto raw_lines = splitLines(s.raw_uneditable_block);
    const int src_ind = raw_lines.empty() ? entry_indent : yaml::leadingSpaces(raw_lines.front());
    yaml::reindentAppend(out, raw_lines, entry_indent - src_ind);
    return;
  }
  const std::string row_id = s.cordis_row_id.empty() ? ("mcp-server-" + s.name) : s.cordis_row_id;
  const std::string mod = s.cordis_module_name.empty() ? std::string(kDefaultMcpRowModule) : s.cordis_module_name;
  out.push_back(yaml::indentStr(entry_indent) + "- id: " + yaml::formatScalar(row_id));
  out.push_back(yaml::indentStr(entry_indent + 2) + "name: " + yaml::formatScalar(mod));
  if (s.disabled) out.push_back(yaml::indentStr(entry_indent + 2) + "disabled: true");
  out.push_back(yaml::indentStr(entry_indent + 2) + "config:");
  appendMcpConfigYaml(out, entry_indent + 4, s);
}

void appendInheritedOverrideSection(std::vector<std::string>& out,
                                    const McpServerConfig& row,
                                    bool emit_disabled,
                                    bool emit_config) {
  const std::string mod = row.cordis_module_name.empty() ? std::string(kDefaultMcpRowModule) : row.cordis_module_name;
  out.push_back("- id: " + yaml::formatScalar(row.cordis_row_id));
  if (emit_config) out.push_back("  name: " + yaml::formatScalar(mod));
  if (emit_disabled) out.push_back(std::string("  disabled: ") + (row.disabled ? "true" : "false"));
  if (emit_config) {
    out.push_back("  config:");
    appendMcpConfigYaml(out, 4, row);
  }
}

// 原位保留顶层 override 的 config: 子块与注释，仅更新或移除其顶层 disabled: 字段
void emitOverrideWithUpdatedDisabled(std::vector<std::string>& out,
                                     const std::vector<std::string>& lines,
                                     size_t begin,
                                     size_t clean_end,
                                     size_t range_end,
                                     bool want_disabled,
                                     bool emit_disabled_line) {
  const std::string val_str = want_disabled ? "true" : "false";
  bool handled = false;
  for (size_t k = begin; k < clean_end; ++k) {
    if (k == begin) {
      const std::string first_t = yaml::trim(lines[k]);
      std::string fk, fv;
      if (first_t.starts_with("- ") &&
          yaml::splitKeyValue(yaml::trim(std::string_view(first_t).substr(2)), fk, fv) && fk == "disabled") {
        out.push_back("- disabled: " + val_str);
        handled = true;
      } else {
        out.push_back(lines[k]);
      }
      continue;
    }
    const std::string t = yaml::trim(lines[k]);
    if (!t.empty() && t.front() != '#' && yaml::leadingSpaces(lines[k]) == 2 && !t.starts_with("- ")) {
      std::string fk, fv;
      if (yaml::splitKeyValue(t, fk, fv)) {
        if (fk == "disabled") {
          if (emit_disabled_line && !handled) out.push_back("  disabled: " + val_str);
          handled = true;
          continue;
        }
        if (fk == "config" && emit_disabled_line && !handled) {
          out.push_back("  disabled: " + val_str);
          handled = true;
        }
      }
    }
    out.push_back(lines[k]);
  }
  if (emit_disabled_line && !handled) {
    out.push_back("  disabled: " + val_str);
  }
  for (size_t k = clean_end; k < range_end; ++k) out.push_back(lines[k]);
}

nlohmann::json canonicalMcpRowFact(const McpServerConfig& row) {
  const std::string row_id = row.cordis_row_id.empty() ? ("mcp-server-" + row.name) : row.cordis_row_id;
  nlohmann::json cfg_json;
  if (row.uneditable) {
    cfg_json = nlohmann::json{{"__uneditable_raw", row.raw_uneditable_block}};
  } else {
    nlohmann::json env_arr = nlohmann::json::array();
    for (const auto& [k, v] : row.env) env_arr.push_back(nlohmann::json::array({k, v}));
    nlohmann::json hdr_arr = nlohmann::json::array();
    for (const auto& [k, v] : row.headers) hdr_arr.push_back(nlohmann::json::array({k, v}));
    cfg_json = nlohmann::json{
        {"args", row.args},
        {"authMode", row.auth_mode},
        {"command", row.command},
        {"cwd", row.cwd},
        {"env", std::move(env_arr)},
        {"headers", std::move(hdr_arr)},
        {"oauthClientId", row.oauth_client_id},
        {"oauthCredentialKey", row.oauth_credential_key},
        {"oauthScopes", row.oauth_scopes},
        {"preservedYamlLines", row.preserved_yaml_lines},
        {"serverName", row.name},
        {"toolCallTimeoutMs", row.tool_call_timeout_ms},
        {"toolLoading", row.tool_loading},
        {"transport", row.transport},
        {"url", row.url},
    };
  }
  return nlohmann::json::array({row_id, std::move(cfg_json), row.disabled, row.inherited});
}

void parseStringArrayField(const std::vector<std::string>& lines,
                           const LineRange& field,
                           std::string_view inline_val,
                           nlohmann::json& out_arr) {
  out_arr = nlohmann::json::array();
  if (inline_val.size() >= 2 && inline_val.front() == '[' && inline_val.back() == ']') {
    for (const auto& item : parseInlineYamlArray(inline_val)) {
      if (!item.empty()) out_arr.push_back(item);
    }
    return;
  }
  for (size_t i = field.begin + 1; i < field.end; ++i) {
    const std::string t = yaml::trim(lines[i]);
    if (t.starts_with("- ")) {
      std::string item = yaml::unquote(std::string_view(t).substr(2));
      if (!item.empty()) out_arr.push_back(std::move(item));
    }
  }
}

}  // namespace

bool isOfficialConnectorPluginId(std::string_view plugin_id) noexcept {
  return plugin_id == "feishu" || plugin_id == "wecom" || plugin_id == "dingtalk" ||
         plugin_id == "tencent-meeting" || plugin_id == "notion" ||
         plugin_id == "tencent-docs" || plugin_id == "linear";
}

bool isSharedConnectorConfigSectionId(std::string_view section_id) noexcept {
  return isOfficialConnectorPluginId(section_id) || section_id == "upstream-skills";
}

std::string computeMcpPatchRevision(const std::vector<McpServerConfig>& rows) {
  nlohmann::json facts = nlohmann::json::array();
  for (const auto& row : rows) facts.push_back(canonicalMcpRowFact(row));
  return crypto::sha256Hex(facts.dump());
}

Result<McpPatchSnapshot> loadLayeredMcpPatch(const std::filesystem::path& home_patch_path,
                                             const std::filesystem::path& desktop_patch_path) {
  std::vector<std::string> home_lines;
  if (!readPatchFileLines(home_patch_path, home_lines)) {
    return Error::make(ErrorDomain::Io, "CORDIS_PATCH_READ_FAILED", "Cannot read home cordis.patch.yml");
  }
  std::vector<std::string> desktop_lines;
  if (!readPatchFileLines(desktop_patch_path, desktop_lines)) {
    return Error::make(ErrorDomain::Io, "CORDIS_PATCH_READ_FAILED", "Cannot read desktop cordis.patch.yml");
  }

  McpPatchSnapshot snap;
  if (!home_lines.empty()) applyPatchFileToMcpRows(home_lines, true, snap.rows);
  if (!desktop_lines.empty()) applyPatchFileToMcpRows(desktop_lines, false, snap.rows);
  snap.revision = computeMcpPatchRevision(snap.rows);
  return snap;
}

Result<void> writeLayeredMcpPatch(const std::filesystem::path& home_patch_path,
                                  const std::filesystem::path& desktop_patch_path,
                                  const std::vector<McpServerConfig>& desired_rows_in) {
  // 1. 读取继承基线（home）与写前合并态（home + desktop）
  std::vector<std::string> home_lines;
  if (!readPatchFileLines(home_patch_path, home_lines)) {
    return Error::make(ErrorDomain::Io, "CORDIS_PATCH_READ_FAILED", "Cannot read home cordis.patch.yml");
  }
  std::vector<McpServerConfig> home_base_rows;
  if (!home_lines.empty()) applyPatchFileToMcpRows(home_lines, true, home_base_rows);
  std::unordered_map<std::string, McpServerConfig> home_base_by_id;
  for (const auto& r : home_base_rows) home_base_by_id[r.cordis_row_id] = r;

  std::vector<std::string> desktop_lines;
  bool uses_crlf = false;
  bool file_existed = false;
  if (!readPatchFileLines(desktop_patch_path, desktop_lines, &uses_crlf, &file_existed)) {
    return Error::make(ErrorDomain::Io, "CORDIS_PATCH_READ_FAILED", "Cannot read desktop cordis.patch.yml");
  }
  std::vector<McpServerConfig> before_rows = home_base_rows;
  if (!desktop_lines.empty()) applyPatchFileToMcpRows(desktop_lines, false, before_rows);
  std::unordered_map<std::string, McpServerConfig> before_by_id;
  for (const auto& r : before_rows) before_by_id[r.cordis_row_id] = r;

  if (!file_existed || desktop_lines.empty()) {
    desktop_lines.clear();
    for (const char* hdr : kDefaultCordisPatchHeader) desktop_lines.emplace_back(hdr);
  }

  // 2. 按 inherited 与非 inherited 归类期望行
  std::vector<McpServerConfig> desired_rows = desired_rows_in;
  std::vector<const McpServerConfig*> desired_non_inherited;
  std::unordered_map<std::string, const McpServerConfig*> desired_non_inherited_by_id;
  std::vector<const McpServerConfig*> desired_inherited;
  for (auto& r : desired_rows) {
    if (r.cordis_row_id.empty()) r.cordis_row_id = "mcp-server-" + r.name;
    if (r.cordis_module_name.empty()) r.cordis_module_name = std::string(kDefaultMcpRowModule);
    if (r.inherited) {
      desired_inherited.push_back(&r);
    } else {
      desired_non_inherited.push_back(&r);
      desired_non_inherited_by_id[r.cordis_row_id] = &r;
    }
  }

  // 3. 单遍预扫描 desktop 顶层项，缓存 - insert: 解析结果并计算需清理的顶层 override ID 集合
  struct CachedTopItem {
    LineRange range;
    size_t clean_end = 0;
    MappingHeader hdr;
    InsertBlockScan insert_scan;
  };
  const auto raw_top_items = splitTopLevelItems(desktop_lines);
  std::vector<CachedTopItem> top_items;
  top_items.reserve(raw_top_items.size());
  std::unordered_set<std::string> desktop_inserted_ids;
  size_t last_insert_idx = raw_top_items.size();
  size_t synthetic_counter = 0;

  for (size_t idx = 0; idx < raw_top_items.size(); ++idx) {
    CachedTopItem ci;
    ci.range = raw_top_items[idx];
    ci.clean_end = trimTrailingSiblingTrivia(desktop_lines, ci.range.begin, ci.range.end, 0);
    ci.hdr = parseMappingHeader(desktop_lines, ci.range.begin, ci.clean_end, 0);
    if (ci.hdr.has_insert) {
      last_insert_idx = idx;
      ci.insert_scan = scanInsertBlock(desktop_lines, ci.range.begin, ci.clean_end,
                                       "desktop-mcp-row-", synthetic_counter);
      for (const auto& e : ci.insert_scan.entries) {
        if (e.is_mcp) desktop_inserted_ids.insert(e.row_id);
      }
    }
    top_items.push_back(std::move(ci));
  }

  std::unordered_set<std::string> purge_override_ids;
  std::unordered_set<std::string> keep_config_override_ids;
  struct InPlaceDisabledPatch {
    bool disabled = false;
    bool emit_disabled_line = true;
  };
  std::unordered_map<size_t, InPlaceDisabledPatch> in_place_disabled_patches;
  for (const auto& old_id : desktop_inserted_ids) {
    if (!desired_non_inherited_by_id.contains(old_id)) purge_override_ids.insert(old_id);
  }
  for (const auto* r : desired_non_inherited) {
    auto bit = before_by_id.find(r->cordis_row_id);
    if ((bit == before_by_id.end() || !sameMcpRow(*r, bit->second)) && !r->uneditable) {
      purge_override_ids.insert(r->cordis_row_id);
    }
  }
  std::vector<const McpServerConfig*> modified_inherited;
  for (const auto* r : desired_inherited) {
    auto bit = before_by_id.find(r->cordis_row_id);
    if (bit == before_by_id.end() || !sameMcpRow(*r, bit->second)) {
      if (r->uneditable) {
        // 继承不可编辑行修改 disabled 时，原位保留桌面顶层 override 的 config: 子块，仅更新 disabled:
        size_t last_cfg_idx = top_items.size();
        bool earlier_sets_disabled = false;
        bool prev_cfg_has_disabled = false;
        for (size_t idx = 0; idx < top_items.size(); ++idx) {
          const auto& ci = top_items[idx];
          if (ci.hdr.has_insert || ci.hdr.id != r->cordis_row_id || !ci.hdr.has_config ||
              (!ci.hdr.name.empty() && !isMcpServerRowModule(ci.hdr.name))) {
            continue;
          }
          if (last_cfg_idx < top_items.size()) earlier_sets_disabled |= prev_cfg_has_disabled;
          last_cfg_idx = idx;
          prev_cfg_has_disabled = ci.hdr.has_disabled;
        }
        if (last_cfg_idx < top_items.size()) {
          auto hit = home_base_by_id.find(r->cordis_row_id);
          const bool home_disabled = (hit != home_base_by_id.end()) ? hit->second.disabled : false;
          in_place_disabled_patches[last_cfg_idx] = {
              r->disabled, (r->disabled != home_disabled) || earlier_sets_disabled};
          keep_config_override_ids.insert(r->cordis_row_id);
          purge_override_ids.insert(r->cordis_row_id);
          continue;
        }
      }
      purge_override_ids.insert(r->cordis_row_id);
      modified_inherited.push_back(r);
    }
  }

  // 4. 重建 desktop_lines：原位保留非 MCP 项、文件注释、uneditable 整块与未变动行
  std::vector<std::string> next_lines;
  next_lines.reserve(desktop_lines.size() + desired_rows.size() * 12);
  const size_t prefix_end = top_items.empty() ? desktop_lines.size() : top_items.front().range.begin;
  for (size_t i = 0; i < prefix_end; ++i) next_lines.push_back(desktop_lines[i]);

  std::unordered_set<std::string> emitted_non_inherited;
  for (size_t idx = 0; idx < top_items.size(); ++idx) {
    const auto& ci = top_items[idx];
    if (ci.hdr.has_insert) {
      std::vector<std::string> rebuilt;
      for (size_t k = ci.range.begin + 1; k < ci.insert_scan.first_entry_line; ++k) {
        rebuilt.push_back(desktop_lines[k]);
      }
      bool kept_any = false;
      for (const auto& e : ci.insert_scan.entries) {
        if (!e.is_mcp) {
          for (size_t k = e.begin; k < e.end; ++k) rebuilt.push_back(desktop_lines[k]);
          kept_any = true;
          continue;
        }
        auto dit = desired_non_inherited_by_id.find(e.row_id);
        if (dit == desired_non_inherited_by_id.end()) continue;
        emitted_non_inherited.insert(e.row_id);
        const McpServerConfig& desired = *dit->second;
        auto bit = before_by_id.find(e.row_id);
        const bool unchanged = (bit != before_by_id.end()) && sameMcpRow(desired, bit->second);
        if (desired.uneditable || unchanged) {
          for (size_t k = e.begin; k < e.end; ++k) rebuilt.push_back(desktop_lines[k]);
        } else {
          appendMcpInsertEntry(rebuilt, ci.insert_scan.entry_indent, desired);
        }
        kept_any = true;
      }
      if (idx == last_insert_idx) {
        for (const auto* r : desired_non_inherited) {
          if (!emitted_non_inherited.insert(r->cordis_row_id).second) continue;
          appendMcpInsertEntry(rebuilt, ci.insert_scan.entry_indent, *r);
          kept_any = true;
        }
      }
      if (kept_any) {
        next_lines.push_back(desktop_lines[ci.range.begin]);
        for (auto& rl : rebuilt) next_lines.push_back(std::move(rl));
      }
      for (size_t k = ci.clean_end; k < ci.range.end; ++k) next_lines.push_back(desktop_lines[k]);
      continue;
    }

    if (auto pit = in_place_disabled_patches.find(idx); pit != in_place_disabled_patches.end()) {
      emitOverrideWithUpdatedDisabled(next_lines, desktop_lines, ci.range.begin, ci.clean_end,
                                      ci.range.end, pit->second.disabled, pit->second.emit_disabled_line);
      continue;
    }

    const bool keep_cfg_override =
        ci.hdr.has_config && !ci.hdr.id.empty() && keep_config_override_ids.contains(ci.hdr.id);
    const bool drop_override =
        !keep_cfg_override && !ci.hdr.id.empty() && purge_override_ids.contains(ci.hdr.id) &&
        (ci.hdr.name.empty() || isMcpServerRowModule(ci.hdr.name));
    if (drop_override) {
      for (size_t k = ci.clean_end; k < ci.range.end; ++k) next_lines.push_back(desktop_lines[k]);
      continue;
    }
    for (size_t k = ci.range.begin; k < ci.range.end; ++k) next_lines.push_back(desktop_lines[k]);
  }

  // 5. 追加尚无 - insert: 容器的新增非 inherited 行
  std::vector<const McpServerConfig*> pending_new;
  for (const auto* r : desired_non_inherited) {
    if (!emitted_non_inherited.contains(r->cordis_row_id)) pending_new.push_back(r);
  }
  if (!pending_new.empty()) {
    yaml::stripTopLevelEmptySequence(next_lines);
    next_lines.push_back("- insert:");
    for (const auto* r : pending_new) appendMcpInsertEntry(next_lines, 4, *r);
  }

  // 6. 为发生变化的 inherited 行追加最小顶层 override
  for (const auto* r : modified_inherited) {
    auto hit = home_base_by_id.find(r->cordis_row_id);
    if (hit == home_base_by_id.end()) continue;
    const bool diff_disabled = (r->disabled != hit->second.disabled);
    const bool diff_config = !r->uneditable && !sameMcpConfigFields(*r, hit->second);
    if (!diff_disabled && !diff_config) continue;
    yaml::stripTopLevelEmptySequence(next_lines);
    appendInheritedOverrideSection(next_lines, *r, diff_disabled, diff_config);
  }

  // 7. 保证顶层始终为合法 YAML 序列
  bool has_top_item = false;
  bool has_empty = false;
  for (const auto& l : next_lines) {
    if (yaml::leadingSpaces(l) != 0) continue;
    const std::string t = yaml::trim(l);
    if (t.starts_with("- ") || t == "-") has_top_item = true;
    else if (t == "[]") has_empty = true;
  }
  if (has_top_item) yaml::stripTopLevelEmptySequence(next_lines);
  else if (!has_empty) next_lines.push_back("[]");

  const char* eol = uses_crlf ? "\r\n" : "\n";
  std::string out;
  out.reserve(next_lines.size() * 40);
  for (const auto& l : next_lines) { out.append(l); out.append(eol); }
  return writeFileAtomic(desktop_patch_path, out, false);
}

void parseOfficialConnectorConfigsFromPatch(
    const std::filesystem::path& patch_path,
    NativeUiConfig& cfg,
    std::unordered_set<std::string>* out_disabled_connectors) {
  std::vector<std::string> lines;
  if (!readPatchFileLines(patch_path, lines) || lines.empty()) return;
  auto recordDisabled = [&](const std::string& key, const MappingHeader& hdr) {
    if (out_disabled_connectors == nullptr || !hdr.has_disabled || hdr.disabled_has_js) return;
    if (hdr.disabled_val) out_disabled_connectors->insert(key);
    else out_disabled_connectors->erase(key);
  };

  for (const auto& item : splitTopLevelItems(lines)) {
    const size_t clean_end = trimTrailingSiblingTrivia(lines, item.begin, item.end, 0);
    const auto hdr = parseMappingHeader(lines, item.begin, clean_end, 0);
    if (hdr.has_insert) continue;
    // 同步采集 connectors / client-ui-connectors 与官方连接器顶层段的 disabled 状态
    if (hdr.id == "connectors" || hdr.id == "client-ui-connectors" ||
        hdr.name == "@deepseek-ai/dsh-client-ui-connectors") {
      recordDisabled("connectors", hdr);
      continue;
    }
    if (!isSharedConnectorConfigSectionId(hdr.id)) continue;
    recordDisabled(hdr.id, hdr);
    if (!hdr.has_config || hdr.config_empty) continue;

    auto& st = cfg.plugins[hdr.id];
    if (!st.config.is_object()) st.config = nlohmann::json::object();

    int field_indent = -1;
    const int cfg_indent = yaml::leadingSpaces(lines[hdr.config_begin]);
    for (const auto& f : splitBlockFields(lines, hdr.config_begin + 1, hdr.config_end, cfg_indent, true, field_indent)) {
      std::string k, v;
      if (!yaml::splitKeyValue(yaml::trim(lines[f.begin]), k, v)) continue;

      if (hdr.id == "feishu") {
        if (k == "binDir" && !v.empty()) st.config["binDir"] = v;
      } else if (hdr.id == "wecom" || hdr.id == "tencent-meeting") {
        if (k == "binDir" && !v.empty()) st.config["binDir"] = v;
        else if (k == "skillsDir" && !v.empty()) st.config["skillsDir"] = v;
      } else if (hdr.id == "dingtalk") {
        if (k == "binDir" && !v.empty()) st.config["binDir"] = v;
        else if (k == "skillsDir" && !v.empty()) st.config["skillsDir"] = v;
        else if (k == "releaseUrls") parseStringArrayField(lines, f, v, st.config["releaseUrls"]);
        else if (k == "releaseTimeoutMs") {
          if (const int64_t ms = parsePositiveInt64(v); ms > 0) st.config["releaseTimeoutMs"] = ms;
        }
      } else if (hdr.id == "notion" || hdr.id == "tencent-docs" || hdr.id == "linear") {
        if (k == "url" && !v.empty()) st.config["url"] = v;
        else if (k == "toolLoading" && (v == "eager" || v == "on-demand")) st.config["toolLoading"] = v;
      } else if (hdr.id == "upstream-skills") {
        if (k == "skillsUrls") parseStringArrayField(lines, f, v, st.config["skillsUrls"]);
        else if (k == "skillsTimeoutMs") {
          if (const int64_t ms = parsePositiveInt64(v); ms > 0) st.config["skillsTimeoutMs"] = ms;
        }
      }
    }
  }
}

}  // namespace dsh::compat
