#include "compat/cordis_yaml_utils.h"

#include <algorithm>
#include <cctype>
#include <cstdio>

namespace dsh::compat::yaml {

namespace {

std::string toLowerAscii(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

bool isEmptySequenceToken(std::string_view trimmed) noexcept {
  if (!trimmed.starts_with("[]")) return false;
  std::string_view rest = trimmed.substr(2);
  while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.remove_prefix(1);
  return rest.empty() || rest.front() == '#';
}

bool isConfigHeaderToken(std::string_view trimmed) noexcept {
  if (!trimmed.starts_with("config:")) return false;
  std::string_view rest = trimmed.substr(7);
  while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.remove_prefix(1);
  if (rest.starts_with("{}")) {
    rest.remove_prefix(2);
    while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.remove_prefix(1);
  }
  return rest.empty() || rest.front() == '#';
}

bool hasInlineEmptyMap(std::string_view trimmed) noexcept {
  if (!trimmed.starts_with("config:")) return false;
  std::string_view rest = trimmed.substr(7);
  while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.remove_prefix(1);
  if (!rest.starts_with("{}")) return false;
  rest.remove_prefix(2);
  while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.remove_prefix(1);
  return rest.empty() || rest.front() == '#';
}

// 若 section 仅剩 id/name 且不含 config/disabled/注释，则整体清理避免留下空段
void pruneEmptySection(std::vector<std::string>& lines, size_t s_begin, size_t s_end) {
  if (s_begin >= s_end || s_end > lines.size()) return;
  bool has_payload = false;
  for (size_t i = s_begin + 1; i < s_end; ++i) {
    const std::string t = trim(lines[i]);
    if (t.empty()) continue;
    if (t.front() == '#') {
      has_payload = true;
      break;
    }
    std::string k, v;
    if (splitKeyValue(t, k, v) && k == "name") continue;
    has_payload = true;
    break;
  }
  if (!has_payload) {
    lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(s_begin),
                lines.begin() + static_cast<std::ptrdiff_t>(s_end));
  }
}

}  // namespace

std::string trim(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
  size_t e = s.size();
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
  return std::string(s.substr(b, e - b));
}

int leadingSpaces(std::string_view line) noexcept {
  int n = 0;
  while (n < static_cast<int>(line.size()) && line[static_cast<size_t>(n)] == ' ') ++n;
  return n;
}

std::string indentStr(int n) {
  return std::string(static_cast<size_t>(std::max(n, 0)), ' ');
}

std::string unquote(std::string_view raw) {
  std::string s = trim(raw);
  if (s.empty()) return {};
  if (s.front() == '"') {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 1; i < s.size(); ++i) {
      if (s[i] == '\\' && i + 1 < s.size()) {
        const char next = s[++i];
        if (next == 'n') out.push_back('\n');
        else if (next == 'r') out.push_back('\r');
        else if (next == 't') out.push_back('\t');
        else out.push_back(next);
      } else if (s[i] == '"') {
        return out;
      } else {
        out.push_back(s[i]);
      }
    }
    return s;
  }
  if (s.front() == '\'') {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 1; i < s.size(); ++i) {
      if (s[i] == '\'' && i + 1 < s.size() && s[i + 1] == '\'') {
        out.push_back('\'');
        ++i;
      } else if (s[i] == '\'') {
        return out;
      } else {
        out.push_back(s[i]);
      }
    }
    return s;
  }
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '#' && (i == 0 || s[i - 1] == ' ' || s[i - 1] == '\t')) {
      return trim(std::string_view(s).substr(0, i));
    }
  }
  return s;
}

bool splitKeyValue(std::string_view trimmed, std::string& out_key, std::string& out_val) {
  if (trimmed.empty()) return false;
  size_t colon = std::string_view::npos;
  if (trimmed.front() == '"') {
    for (size_t i = 1; i < trimmed.size(); ++i) {
      if (trimmed[i] == '\\' && i + 1 < trimmed.size()) ++i;
      else if (trimmed[i] == '"') {
        colon = trimmed.find(':', i + 1);
        break;
      }
    }
  } else if (trimmed.front() == '\'') {
    for (size_t i = 1; i < trimmed.size(); ++i) {
      if (trimmed[i] == '\'' && i + 1 < trimmed.size() && trimmed[i + 1] == '\'') ++i;
      else if (trimmed[i] == '\'') {
        colon = trimmed.find(':', i + 1);
        break;
      }
    }
  } else {
    colon = trimmed.find(": ");
    if (colon == std::string_view::npos) {
      if (trimmed.back() == ':') colon = trimmed.size() - 1;
      else colon = trimmed.find(':');
    }
  }
  if (colon == std::string_view::npos) return false;
  out_key = unquote(trimmed.substr(0, colon));
  out_val = unquote(trimmed.substr(colon + 1));
  return !out_key.empty();
}

std::string formatScalar(std::string_view val, bool raw_literal) {
  if (raw_literal) return std::string(val);
  bool needs_quote = val.empty();
  if (!needs_quote) {
    const char first = val.front();
    const char last = val.back();
    if (first == ' ' || first == '\t' || last == ' ' || last == '\t' || last == ':') {
      needs_quote = true;
    } else if (std::string_view("-?:,[]{}#&*!|>'\"%@`").find(first) != std::string_view::npos) {
      needs_quote = true;
    }
  }
  if (!needs_quote) {
    const std::string low = toLowerAscii(val);
    if (low == "null" || low == "~" || low == "true" || low == "false" ||
        low == "yes" || low == "no" || low == "on" || low == "off") {
      needs_quote = true;
    }
  }
  if (!needs_quote) {
    for (size_t i = 0; i < val.size(); ++i) {
      const char c = val[i];
      if (c == '"' || c == '\'' || c == '\\' || c == '\n' || c == '\r' || c == '\t' ||
          static_cast<unsigned char>(c) < 0x20) {
        needs_quote = true;
        break;
      }
      if (c == ':' && i + 1 < val.size() && (val[i + 1] == ' ' || val[i + 1] == '\t')) {
        needs_quote = true;
        break;
      }
      if (c == '#' && i > 0 && (val[i - 1] == ' ' || val[i - 1] == '\t')) {
        needs_quote = true;
        break;
      }
    }
  }
  if (!needs_quote) return std::string(val);

  std::string out;
  out.reserve(val.size() + 2);
  out.push_back('"');
  for (char c : val) {
    if (c == '\\' || c == '"') {
      out.push_back('\\');
      out.push_back(c);
    } else if (c == '\n') {
      out.append("\\n");
    } else if (c == '\r') {
      out.append("\\r");
    } else if (c == '\t') {
      out.append("\\t");
    } else {
      out.push_back(c);
    }
  }
  out.push_back('"');
  return out;
}

std::string formatKey(std::string_view key) {
  return formatScalar(key, false);
}

std::string formatDoubleClean(double v) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.6f", v);
  std::string s(buf);
  while (s.find('.') != std::string::npos && (s.back() == '0' || s.back() == '.')) {
    const bool dot = (s.back() == '.');
    s.pop_back();
    if (dot) break;
  }
  return s.empty() ? "0" : s;
}

void reindentAppend(std::vector<std::string>& dst, const std::vector<std::string>& src, int delta) {
  for (const auto& ln : src) {
    if (delta == 0) dst.push_back(ln);
    else if (delta > 0) dst.push_back(indentStr(delta) + ln);
    else {
      const size_t strip = static_cast<size_t>(std::min(leadingSpaces(ln), -delta));
      dst.push_back(ln.substr(strip));
    }
  }
}

void stripTopLevelEmptySequence(std::vector<std::string>& lines) {
  std::erase_if(lines, [](const std::string& l) {
    return leadingSpaces(l) == 0 && isEmptySequenceToken(trim(l));
  });
}

bool findSectionRange(const std::vector<std::string>& lines,
                      std::string_view target_id,
                      size_t& out_start,
                      size_t& out_end) {
  for (size_t i = 0; i < lines.size(); ++i) {
    if (leadingSpaces(lines[i]) != 0) continue;
    const std::string t = trim(lines[i]);
    if (!t.starts_with("- ")) continue;
    std::string k, v;
    if (!splitKeyValue(trim(std::string_view(t).substr(2)), k, v) || k != "id" || v != target_id) continue;
    size_t j = i + 1;
    while (j < lines.size()) {
      const std::string jt = trim(lines[j]);
      if (!jt.empty() && jt.front() != '#' && leadingSpaces(lines[j]) == 0 && jt.starts_with("- ")) break;
      ++j;
    }
    out_start = i;
    out_end = j;
    return true;
  }
  return false;
}

bool patchSectionInPlace(std::vector<std::string>& lines, const SyncSection& sec) {
  size_t s_begin = 0;
  size_t s_end = 0;
  if (!findSectionRange(lines, sec.id, s_begin, s_end)) {
    bool any_non_default = false;
    for (const auto& kv : sec.entries) {
      if (!kv.is_default && !kv.value.empty()) {
        any_non_default = true;
        break;
      }
    }
    if (!any_non_default) return false;
    stripTopLevelEmptySequence(lines);
    lines.push_back("- id: " + sec.id);
    lines.push_back("  name: \"" + sec.package_name + "\"");
    lines.push_back("  config:");
    for (const auto& kv : sec.entries) {
      if (kv.value.empty() || kv.is_default) continue;
      lines.push_back("    " + kv.key + ": " + formatScalar(kv.value, kv.raw_literal));
    }
    return true;
  }

  size_t cfg_line = s_end;
  int cfg_indent = -1;
  for (size_t i = s_begin + 1; i < s_end; ++i) {
    const std::string t = trim(lines[i]);
    if (t.empty() || t.front() == '#') continue;
    const int ind = leadingSpaces(lines[i]);
    if (ind <= 2 && isConfigHeaderToken(t)) {
      cfg_line = i;
      cfg_indent = ind;
      break;
    }
  }

  bool changed = false;
  if (cfg_line == s_end) {
    bool any_non_default = false;
    for (const auto& kv : sec.entries) {
      if (!kv.is_default && !kv.value.empty()) {
        any_non_default = true;
        break;
      }
    }
    if (!any_non_default) return false;
    std::vector<std::string> ins;
    ins.push_back("  config:");
    for (const auto& kv : sec.entries) {
      if (kv.value.empty() || kv.is_default) continue;
      ins.push_back("    " + kv.key + ": " + formatScalar(kv.value, kv.raw_literal));
    }
    lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(s_end), ins.begin(), ins.end());
    return true;
  }

  size_t cfg_end = cfg_line + 1;
  int child_indent = cfg_indent + 2;
  bool found_child_indent = false;
  for (size_t i = cfg_line + 1; i < s_end; ++i) {
    const std::string t = trim(lines[i]);
    if (t.empty() || t.front() == '#') continue;
    const int ind = leadingSpaces(lines[i]);
    if (ind <= cfg_indent) break;
    if (!found_child_indent) {
      child_indent = ind;
      found_child_indent = true;
    }
    cfg_end = i + 1;
  }

  std::vector<SyncKv> to_insert;
  for (const auto& kv : sec.entries) {
    const bool want_remove = kv.remove_when_default && (kv.is_default || kv.value.empty());
    if (!want_remove && kv.value.empty()) continue;
    bool found = false;
    for (size_t i = cfg_line + 1; i < cfg_end; ++i) {
      const std::string t = trim(lines[i]);
      if (t.empty() || t.front() == '#') continue;
      if (leadingSpaces(lines[i]) != child_indent) continue;
      std::string k, v;
      if (!splitKeyValue(t, k, v) || k != kv.key) continue;
      found = true;
      if (want_remove) {
        // 移除恢复默认/置空的已有键，避免原版继续读取过时覆写值
        lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(i));
        --cfg_end;
        --s_end;
        changed = true;
      } else if (v != kv.value) {
        lines[i] = indentStr(child_indent) + kv.key + ": " + formatScalar(kv.value, kv.raw_literal);
        changed = true;
      }
      break;
    }
    if (!found && !want_remove && !kv.is_default) {
      to_insert.push_back(kv);
    }
  }

  if (!to_insert.empty()) {
    if (hasInlineEmptyMap(trim(lines[cfg_line]))) {
      lines[cfg_line] = indentStr(cfg_indent) + "config:";
    }
    std::vector<std::string> ins;
    for (const auto& kv : to_insert) {
      ins.push_back(indentStr(child_indent) + kv.key + ": " + formatScalar(kv.value, kv.raw_literal));
    }
    lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(cfg_end), ins.begin(), ins.end());
    changed = true;
  } else if (changed) {
    bool cfg_has_children = false;
    for (size_t i = cfg_line + 1; i < s_end; ++i) {
      const std::string t = trim(lines[i]);
      if (t.empty() || t.front() == '#') continue;
      if (leadingSpaces(lines[i]) <= cfg_indent) break;
      cfg_has_children = true;
      break;
    }
    if (!cfg_has_children && cfg_line < s_end) {
      lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(cfg_line));
      pruneEmptySection(lines, s_begin, s_end - 1);
    }
  }
  return changed;
}

bool patchConfigSubBlock(std::vector<std::string>& lines,
                         std::string_view section_id,
                         std::string_view package_name,
                         std::string_view key,
                         const std::vector<std::string>& replacement_at_indent4) {
  size_t s_begin = 0;
  size_t s_end = 0;
  if (!findSectionRange(lines, section_id, s_begin, s_end)) {
    if (replacement_at_indent4.empty()) return false;
    stripTopLevelEmptySequence(lines);
    lines.push_back("- id: " + std::string(section_id));
    lines.push_back("  name: \"" + std::string(package_name) + "\"");
    lines.push_back("  config:");
    for (const auto& rl : replacement_at_indent4) lines.push_back(rl);
    return true;
  }

  size_t cfg_line = s_end;
  int cfg_indent = -1;
  for (size_t i = s_begin + 1; i < s_end; ++i) {
    const std::string t = trim(lines[i]);
    if (t.empty() || t.front() == '#') continue;
    const int ind = leadingSpaces(lines[i]);
    if (ind <= 2 && isConfigHeaderToken(t)) {
      cfg_line = i;
      cfg_indent = ind;
      break;
    }
  }

  if (cfg_line == s_end) {
    if (replacement_at_indent4.empty()) return false;
    std::vector<std::string> ins;
    ins.push_back("  config:");
    for (const auto& rl : replacement_at_indent4) ins.push_back(rl);
    lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(s_end), ins.begin(), ins.end());
    return true;
  }

  size_t cfg_end = cfg_line + 1;
  int child_indent = cfg_indent + 2;
  bool found_child_indent = false;
  for (size_t i = cfg_line + 1; i < s_end; ++i) {
    const std::string t = trim(lines[i]);
    if (t.empty() || t.front() == '#') continue;
    const int ind = leadingSpaces(lines[i]);
    if (ind <= cfg_indent) break;
    if (!found_child_indent) {
      child_indent = ind;
      found_child_indent = true;
    }
    cfg_end = i + 1;
  }

  std::vector<std::string> adjusted;
  adjusted.reserve(replacement_at_indent4.size());
  reindentAppend(adjusted, replacement_at_indent4, child_indent - 4);

  size_t k_begin = cfg_end;
  size_t k_end = cfg_end;
  for (size_t i = cfg_line + 1; i < cfg_end; ++i) {
    const std::string t = trim(lines[i]);
    if (t.empty() || t.front() == '#') continue;
    if (leadingSpaces(lines[i]) != child_indent) continue;
    std::string k, v;
    if (!splitKeyValue(t, k, v) || k != key) continue;
    k_begin = i;
    k_end = i + 1;
    while (k_end < cfg_end) {
      const std::string nt = trim(lines[k_end]);
      if (nt.empty() || nt.front() == '#') {
        ++k_end;
        continue;
      }
      const int nind = leadingSpaces(lines[k_end]);
      if (nind > child_indent || (nind == child_indent && nt.starts_with("- "))) {
        ++k_end;
        continue;
      }
      break;
    }
    while (k_end > k_begin + 1) {
      const std::string prev_t = trim(lines[k_end - 1]);
      if (prev_t.empty() || prev_t.front() == '#') --k_end;
      else break;
    }
    break;
  }

  if (k_begin == cfg_end) {
    if (adjusted.empty()) return false;
    if (hasInlineEmptyMap(trim(lines[cfg_line]))) {
      lines[cfg_line] = indentStr(cfg_indent) + "config:";
    }
    lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(cfg_end), adjusted.begin(), adjusted.end());
    return true;
  }

  if (k_end - k_begin == adjusted.size()) {
    bool identical = true;
    for (size_t i = 0; i < adjusted.size(); ++i) {
      if (lines[k_begin + i] != adjusted[i]) {
        identical = false;
        break;
      }
    }
    if (identical) return false;
  }

  lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(k_begin),
              lines.begin() + static_cast<std::ptrdiff_t>(k_end));
  if (!adjusted.empty()) {
    lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(k_begin), adjusted.begin(), adjusted.end());
    return true;
  }

  size_t new_s_begin = 0;
  size_t new_s_end = 0;
  if (findSectionRange(lines, section_id, new_s_begin, new_s_end)) {
    bool cfg_has_children = false;
    for (size_t i = cfg_line + 1; i < new_s_end; ++i) {
      const std::string t = trim(lines[i]);
      if (t.empty() || t.front() == '#') continue;
      if (leadingSpaces(lines[i]) <= cfg_indent) break;
      cfg_has_children = true;
      break;
    }
    if (!cfg_has_children && cfg_line < new_s_end) {
      lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(cfg_line));
      pruneEmptySection(lines, new_s_begin, new_s_end - 1);
    }
  }
  return true;
}

bool patchSectionDisabled(std::vector<std::string>& lines,
                          std::string_view section_id,
                          std::string_view package_name,
                          bool disabled) {
  size_t s_begin = 0;
  size_t s_end = 0;
  if (!findSectionRange(lines, section_id, s_begin, s_end)) {
    if (!disabled) return false;
    stripTopLevelEmptySequence(lines);
    lines.push_back("- id: " + std::string(section_id));
    lines.push_back("  name: \"" + std::string(package_name) + "\"");
    lines.push_back("  disabled: true");
    return true;
  }

  size_t dis_line = s_end;
  size_t insert_pos = s_begin + 1;
  for (size_t i = s_begin + 1; i < s_end; ++i) {
    const std::string t = trim(lines[i]);
    if (t.empty() || t.front() == '#') continue;
    if (leadingSpaces(lines[i]) != 2) continue;
    std::string k, v;
    if (!splitKeyValue(t, k, v)) continue;
    if (k == "name") insert_pos = i + 1;
    else if (k == "disabled") {
      dis_line = i;
      break;
    }
  }

  if (disabled) {
    if (dis_line < s_end) {
      if (trim(lines[dis_line]) == "disabled: true") return false;
      lines[dis_line] = "  disabled: true";
      return true;
    }
    lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insert_pos), "  disabled: true");
    return true;
  }

  if (dis_line < s_end) {
    lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(dis_line));
    pruneEmptySection(lines, s_begin, s_end - 1);
    return true;
  }
  return false;
}


// ---------------------------------------------------------------------------
// rc.4 Include 方言解析：把 cordis patch 列表（YAML 或等价 JSON）解析为有序 JSON。
// !!js 标量保留为 {"__jsExpr": "<源码>"}，不在本机执行；不支持的结构显式报错。
// ---------------------------------------------------------------------------

namespace {

using OrderedJson = nlohmann::ordered_json;

struct EntryParseFailure {
  std::string message;
};

struct EntryLine {
  int number = 0;     // 1 起
  int raw_index = 0;  // raw_ 下标
  int indent = 0;
  std::string text;   // 去缩进、去行尾空白后的内容
};

std::string ltrimAscii(std::string_view s) {
  size_t i = 0;
  while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
  return std::string(s.substr(i));
}

void appendUtf8CodePoint(std::string& out, uint32_t cp) {
  if (cp <= 0x7F) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FF) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0xFFFF) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

int hexDigit(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool isEntrySeqToken(std::string_view t) noexcept {
  return t == "-" || t.starts_with("- ") || t.starts_with("-\t");
}

OrderedJson jsExprValue(std::string source) {
  OrderedJson value = OrderedJson::object();
  value["__jsExpr"] = std::move(source);
  return value;
}

// 读取从 s[i] 开始的引号标量；返回解析后的文本，i 移到闭引号之后。
std::string parseQuotedAt(const std::string& s, size_t& i, int line) {
  const char quote = s[i];
  ++i;
  std::string out;
  if (quote == '\'') {
    while (i < s.size()) {
      if (s[i] == '\'') {
        if (i + 1 < s.size() && s[i + 1] == '\'') {
          out.push_back('\'');
          i += 2;
          continue;
        }
        ++i;
        return out;
      }
      out.push_back(s[i++]);
    }
    throw EntryParseFailure{"line " + std::to_string(line) + ": unterminated single-quoted scalar"};
  }
  while (i < s.size()) {
    const char c = s[i++];
    if (c == '"') return out;
    if (c != '\\') {
      out.push_back(c);
      continue;
    }
    if (i >= s.size()) break;
    const char e = s[i++];
    switch (e) {
      case 'n': out.push_back('\n'); break;
      case 'r': out.push_back('\r'); break;
      case 't': out.push_back('\t'); break;
      case 'b': out.push_back('\b'); break;
      case 'f': out.push_back('\f'); break;
      case 'v': out.push_back('\v'); break;
      case 'a': out.push_back('\a'); break;
      case 'e': out.push_back('\x1b'); break;
      case '0': out.push_back('\0'); break;
      case '"': out.push_back('"'); break;
      case '/': out.push_back('/'); break;
      case '\\': out.push_back('\\'); break;
      case 'x':
      case 'u':
      case 'U': {
        const int digits = e == 'x' ? 2 : (e == 'u' ? 4 : 8);
        if (i + static_cast<size_t>(digits) > s.size()) {
          throw EntryParseFailure{"line " + std::to_string(line) + ": incomplete unicode escape"};
        }
        uint32_t cp = 0;
        for (int k = 0; k < digits; ++k) {
          const int d = hexDigit(s[i + static_cast<size_t>(k)]);
          if (d < 0) throw EntryParseFailure{"line " + std::to_string(line) + ": invalid unicode escape"};
          cp = (cp << 4) | static_cast<uint32_t>(d);
        }
        i += static_cast<size_t>(digits);
        // 代理对：把紧随的低代理合并为一个码点
        if (e == 'u' && cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= s.size() && s[i] == '\\' && s[i + 1] == 'u') {
          uint32_t low = 0;
          bool ok = true;
          for (size_t k = 0; k < 4; ++k) {
            const int d = hexDigit(s[i + 2 + k]);
            if (d < 0) { ok = false; break; }
            low = (low << 4) | static_cast<uint32_t>(d);
          }
          if (ok && low >= 0xDC00 && low <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
            i += 6;
          }
        }
        appendUtf8CodePoint(out, cp);
        break;
      }
      default: out.push_back(e); break;
    }
  }
  throw EntryParseFailure{"line " + std::to_string(line) + ": unterminated double-quoted scalar"};
}

// 去 plain 标量行尾注释（# 前必须是空白或位于开头）。
std::string stripPlainComment(std::string_view s) {
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '#' && (i == 0 || s[i - 1] == ' ' || s[i - 1] == '\t')) return trim(s.substr(0, i));
  }
  return trim(s);
}

bool parseIntToken(const std::string& t, int64_t& out) {
  if (t.empty()) return false;
  size_t i = 0;
  bool neg = false;
  if (t[i] == '+' || t[i] == '-') {
    neg = t[i] == '-';
    ++i;
  }
  if (i >= t.size()) return false;
  uint64_t v = 0;
  const uint64_t limit = neg ? static_cast<uint64_t>(INT64_MAX) + 1 : static_cast<uint64_t>(INT64_MAX);
  for (; i < t.size(); ++i) {
    if (t[i] < '0' || t[i] > '9') return false;
    const uint64_t d = static_cast<uint64_t>(t[i] - '0');
    if (v > (limit - d) / 10) return false;
    v = v * 10 + d;
  }
  out = neg ? static_cast<int64_t>(0 - v) : static_cast<int64_t>(v);
  return true;
}

// YAML 1.2 core schema 的 plain 标量解码（null/布尔/整数/浮点/字符串）。
OrderedJson plainScalarValue(const std::string& raw) {
  const std::string t = trim(raw);
  if (t.empty() || t == "~" || t == "null" || t == "Null" || t == "NULL") return nullptr;
  if (t == "true" || t == "True" || t == "TRUE") return true;
  if (t == "false" || t == "False" || t == "FALSE") return false;
  int64_t iv = 0;
  if (parseIntToken(t, iv)) return iv;
  const bool numericShape = t.find('.') != std::string::npos || t.find('e') != std::string::npos ||
                            t.find('E') != std::string::npos;
  if (numericShape) {
    char* end = nullptr;
    const double dv = std::strtod(t.c_str(), &end);
    if (end && end != t.c_str() && *end == '\0') return dv;
  }
  return t;
}

// 统计 flow 文本中尚未闭合的大括号/方括号深度（忽略引号与注释）。
int flowDepth(std::string_view s) {
  int depth = 0;
  bool in_single = false;
  bool in_double = false;
  bool escaped = false;
  bool in_comment = false;
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (in_comment) {
      if (c == '\n') in_comment = false;
      continue;
    }
    if (in_double) {
      if (escaped) escaped = false;
      else if (c == '\\') escaped = true;
      else if (c == '"') in_double = false;
      continue;
    }
    if (in_single) {
      if (c == '\'') {
        if (i + 1 < s.size() && s[i + 1] == '\'') ++i;
        else in_single = false;
      }
      continue;
    }
    if (c == '"') in_double = true;
    else if (c == '\'') in_single = true;
    else if (c == '#' && (i == 0 || std::isspace(static_cast<unsigned char>(s[i - 1])))) in_comment = true;
    else if (c == '{' || c == '[') ++depth;
    else if (c == '}' || c == ']') --depth;
  }
  return depth;
}

// 解析 flow 映射/序列（同时兼容 JSON 与 YAML flow 风格）。
class EntryFlowParser {
 public:
  EntryFlowParser(std::string text, int start_line) : s_(std::move(text)), start_line_(start_line) {}

  OrderedJson parseDocumentValue() {
    OrderedJson v = parseValue();
    skipWs();
    if (i_ < s_.size()) fail("unexpected trailing content after flow value");
    return v;
  }

 private:
  std::string s_;
  int start_line_ = 0;
  size_t i_ = 0;

  [[noreturn]] void fail(const std::string& msg) const {
    int line = start_line_;
    for (size_t k = 0; k < i_ && k < s_.size(); ++k) {
      if (s_[k] == '\n') ++line;
    }
    throw EntryParseFailure{"line " + std::to_string(line) + ": " + msg};
  }

  void skipWs() {
    while (i_ < s_.size()) {
      const char c = s_[i_];
      if (std::isspace(static_cast<unsigned char>(c))) {
        ++i_;
      } else if (c == '#' && (i_ == 0 || std::isspace(static_cast<unsigned char>(s_[i_ - 1])))) {
        while (i_ < s_.size() && s_[i_] != '\n') ++i_;
      } else {
        break;
      }
    }
  }

  OrderedJson parseValue() {
    skipWs();
    if (i_ >= s_.size()) fail("unexpected end of flow collection");
    const char c = s_[i_];
    if (c == '{') {
      ++i_;
      return parseMappingBody();
    }
    if (c == '[') {
      ++i_;
      return parseSequenceBody();
    }
    if (c == '"' || c == '\'') {
      std::string q = parseQuotedAt(s_, i_, start_line_);
      return q;
    }
    if (c == '!') return parseTagged();
    if (c == '&' || c == '*') fail("YAML anchors and aliases are not supported");
    return parsePlain();
  }

  OrderedJson parseTagged() {
    const size_t tag_start = i_;
    while (i_ < s_.size() && !std::isspace(static_cast<unsigned char>(s_[i_])) && s_[i_] != ',' &&
           s_[i_] != '}' && s_[i_] != ']') {
      ++i_;
    }
    const std::string tag = s_.substr(tag_start, i_ - tag_start);
    skipWs();
    std::string source;
    if (i_ < s_.size() && (s_[i_] == '"' || s_[i_] == '\'')) {
      source = parseQuotedAt(s_, i_, start_line_);
    } else {
      const size_t begin = i_;
      while (i_ < s_.size() && s_[i_] != ',' && s_[i_] != '}' && s_[i_] != ']' && s_[i_] != '\n') ++i_;
      source = trim(s_.substr(begin, i_ - begin));
    }
    if (tag.starts_with("!!js")) {
      if (source.empty()) fail("!!js scalar requires an expression");
      return jsExprValue(std::move(source));
    }
    if (tag == "!!str") return source;
    fail("unsupported YAML tag " + tag);
  }

  OrderedJson parsePlain() {
    const size_t begin = i_;
    while (i_ < s_.size()) {
      const char c = s_[i_];
      if (c == ',' || c == ']' || c == '}' || c == '\n') break;
      if (c == '#' && i_ > begin && std::isspace(static_cast<unsigned char>(s_[i_ - 1]))) break;
      ++i_;
    }
    return plainScalarValue(trim(s_.substr(begin, i_ - begin)));
  }

  std::string parseKey() {
    skipWs();
    if (i_ >= s_.size()) fail("unexpected end of flow mapping");
    if (s_[i_] == '"' || s_[i_] == '\'') return parseQuotedAt(s_, i_, start_line_);
    const size_t begin = i_;
    while (i_ < s_.size() && s_[i_] != ':' && s_[i_] != '}' && s_[i_] != ',' && s_[i_] != '\n') ++i_;
    return trim(s_.substr(begin, i_ - begin));
  }

  OrderedJson parseMappingBody() {
    OrderedJson obj = OrderedJson::object();
    skipWs();
    if (i_ < s_.size() && s_[i_] == '}') {
      ++i_;
      return obj;
    }
    while (true) {
      skipWs();
      if (i_ >= s_.size()) fail("unterminated flow mapping");
      std::string key = parseKey();
      if (key.empty()) fail("empty key in flow mapping");
      skipWs();
      if (i_ >= s_.size() || s_[i_] != ':') fail("expected ':' in flow mapping");
      ++i_;
      OrderedJson val = parseValue();
      obj[key] = std::move(val);
      skipWs();
      if (i_ >= s_.size()) fail("unterminated flow mapping");
      if (s_[i_] == ',') {
        ++i_;
        skipWs();
        if (i_ < s_.size() && s_[i_] == '}') fail("trailing comma in flow mapping");
        continue;
      }
      if (s_[i_] == '}') {
        ++i_;
        return obj;
      }
      fail("expected ',' or '}' in flow mapping");
    }
  }

  OrderedJson parseSequenceBody() {
    OrderedJson arr = OrderedJson::array();
    skipWs();
    if (i_ < s_.size() && s_[i_] == ']') {
      ++i_;
      return arr;
    }
    while (true) {
      arr.push_back(parseValue());
      skipWs();
      if (i_ >= s_.size()) fail("unterminated flow sequence");
      if (s_[i_] == ',') {
        ++i_;
        skipWs();
        if (i_ < s_.size() && s_[i_] == ']') fail("trailing comma in flow sequence");
        continue;
      }
      if (s_[i_] == ']') {
        ++i_;
        return arr;
      }
      fail("expected ',' or ']' in flow sequence");
    }
  }
};

// 块风格解析器：缩进映射/序列、引号与 plain 标量、块标量、flow 值、注释。
class EntryBlockParser {
 public:
  explicit EntryBlockParser(std::string_view content) {
    if (content.starts_with("\xEF\xBB\xBF")) content.remove_prefix(3);
    size_t start = 0;
    while (start <= content.size()) {
      const size_t nl = content.find('\n', start);
      std::string ln(content.substr(start, nl == std::string_view::npos ? std::string_view::npos : nl - start));
      if (!ln.empty() && ln.back() == '\r') ln.pop_back();
      raw_.push_back(std::move(ln));
      if (nl == std::string_view::npos) break;
      start = nl + 1;
    }
    for (size_t r = 0; r < raw_.size(); ++r) {
      const std::string& ln = raw_[r];
      int indent = 0;
      while (indent < static_cast<int>(ln.size()) && ln[indent] == ' ') ++indent;
      if (indent < static_cast<int>(ln.size()) && ln[indent] == '\t') {
        fail(static_cast<int>(r) + 1, "tab characters are not allowed for indentation");
      }
      size_t end = ln.size();
      while (end > static_cast<size_t>(indent) && (ln[end - 1] == ' ' || ln[end - 1] == '\t')) --end;
      std::string text = ln.substr(static_cast<size_t>(indent), end - static_cast<size_t>(indent));
      if (text.empty() || text[0] == '#') continue;
      if (indent == 0 && (text == "---" || text == "...")) continue;
      content_.push_back(EntryLine{static_cast<int>(r) + 1, static_cast<int>(r), indent, std::move(text)});
    }
  }

  EntryYamlDocument parse() {
    EntryYamlDocument doc;
    if (content_.empty()) return doc;  // 空文档按空 patch 列表处理
    const EntryLine first = content_.front();
    if (first.text[0] == '[' || first.text[0] == '{') {
      std::string all;
      for (size_t r = static_cast<size_t>(first.raw_index); r < raw_.size(); ++r) {
        all += raw_[r];
        all.push_back('\n');
      }
      EntryFlowParser fp(std::move(all), first.number);
      OrderedJson value = fp.parseDocumentValue();
      if (!value.is_array()) fail(first.number, "patch list must be a top-level YAML array of loader patch entries");
      doc.value = std::move(value);
      return doc;
    }
    top_lines_ = &doc.entry_lines;
    top_indent_ = first.indent;
    OrderedJson value = parseBlock(first.indent);
    if (pos_ < content_.size()) fail(content_[pos_].number, "unexpected content (check indentation)");
    if (!value.is_array()) fail(first.number, "patch list must be a top-level YAML array of loader patch entries");
    doc.value = std::move(value);
    return doc;
  }

 private:
  std::vector<std::string> raw_;
  std::vector<EntryLine> content_;
  size_t pos_ = 0;
  std::vector<int>* top_lines_ = nullptr;
  int top_indent_ = -1;

  [[noreturn]] static void fail(int line, const std::string& msg) {
    throw EntryParseFailure{"line " + std::to_string(line) + ": " + msg};
  }

  bool splitMapping(const std::string& text, int line, std::string& key, std::string& raw_val) {
    if (text.empty()) return false;
    if (text[0] == '"' || text[0] == '\'') {
      size_t i = 0;
      std::string q = parseQuotedAt(text, i, line);
      while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
      if (i >= text.size() || text[i] != ':') return false;
      key = std::move(q);
      raw_val = ltrimAscii(std::string_view(text).substr(i + 1));
      return true;
    }
    for (size_t i = 0; i < text.size(); ++i) {
      if (text[i] != ':') continue;
      if (i + 1 == text.size() || text[i + 1] == ' ' || text[i + 1] == '\t') {
        key = trim(text.substr(0, i));
        if (key.empty()) return false;
        raw_val = ltrimAscii(std::string_view(text).substr(i + 1));
        return true;
      }
    }
    return false;
  }

  OrderedJson parseBlock(int indent) {
    if (pos_ >= content_.size()) return nullptr;
    if (isEntrySeqToken(content_[pos_].text)) return parseSequence(indent);
    return parseMapping(indent);
  }

  OrderedJson parseSequence(int indent) {
    OrderedJson arr = OrderedJson::array();
    while (pos_ < content_.size()) {
      const EntryLine cur = content_[pos_];
      if (cur.indent < indent) break;
      if (cur.indent > indent) fail(cur.number, "unexpected indentation in sequence");
      if (!isEntrySeqToken(cur.text)) break;
      if (top_lines_ != nullptr && indent == top_indent_) top_lines_->push_back(cur.number);
      size_t after = 1;
      while (after < cur.text.size() && cur.text[after] == ' ') ++after;
      const std::string rest = cur.text.substr(after);
      const int child_indent = indent + static_cast<int>(after);
      ++pos_;
      if (rest.empty() || rest[0] == '#') {
        if (pos_ < content_.size() && content_[pos_].indent > indent) {
          arr.push_back(parseBlock(content_[pos_].indent));
        } else {
          arr.push_back(nullptr);
        }
        continue;
      }
      if (isEntrySeqToken(rest)) fail(cur.number, "nested inline sequences are not supported");
      std::string key, raw_val;
      if (splitMapping(rest, cur.number, key, raw_val)) {
        arr.push_back(parseInlineMapping(child_indent, cur.number, cur.raw_index, rest));
      } else {
        arr.push_back(parseInlineValue(rest, cur.number, indent, cur.raw_index));
      }
    }
    return arr;
  }

  OrderedJson parseInlineMapping(int map_indent, int first_line, int first_raw_index, std::string text) {
    OrderedJson obj = OrderedJson::object();
    int line_no = first_line;
    int raw_index = first_raw_index;
    while (true) {
      std::string key, raw_val;
      if (!splitMapping(text, line_no, key, raw_val)) fail(line_no, "expected a mapping key");
      obj[key] = parseMappingValue(raw_val, line_no, map_indent, raw_index);
      if (pos_ >= content_.size()) break;
      const EntryLine next = content_[pos_];
      if (next.indent < map_indent) break;
      if (next.indent > map_indent) fail(next.number, "unexpected indentation in mapping");
      if (isEntrySeqToken(next.text)) break;
      text = next.text;
      line_no = next.number;
      raw_index = next.raw_index;
      ++pos_;
    }
    return obj;
  }

  OrderedJson parseMapping(int indent) {
    OrderedJson obj = OrderedJson::object();
    while (pos_ < content_.size()) {
      const EntryLine cur = content_[pos_];
      if (cur.indent < indent) break;
      if (cur.indent > indent) fail(cur.number, "unexpected indentation in mapping");
      if (isEntrySeqToken(cur.text)) break;
      ++pos_;
      std::string key, raw_val;
      if (!splitMapping(cur.text, cur.number, key, raw_val)) fail(cur.number, "expected 'key: value'");
      obj[key] = parseMappingValue(raw_val, cur.number, indent, cur.raw_index);
    }
    return obj;
  }

  OrderedJson parseMappingValue(const std::string& raw_val_in, int line, int key_indent, int header_raw_index) {
    const std::string raw = ltrimAscii(raw_val_in);
    if (raw.empty() || raw[0] == '#') {
      if (pos_ < content_.size()) {
        const EntryLine next = content_[pos_];
        if (next.indent > key_indent || (next.indent == key_indent && isEntrySeqToken(next.text))) {
          return parseBlock(next.indent);
        }
      }
      return nullptr;
    }
    return parseInlineValue(raw, line, key_indent, header_raw_index);
  }

  OrderedJson parseInlineValue(const std::string& raw, int line, int parent_indent, int header_raw_index) {
    if (raw.empty()) return nullptr;
    const char c = raw[0];
    if (c == '!') return parseTaggedScalar(raw, line);
    if (c == '&' || c == '*') fail(line, "YAML anchors and aliases are not supported");
    if (c == '{' || c == '[') {
      std::string text = gatherFlow(raw, line, header_raw_index);
      EntryFlowParser fp(std::move(text), line);
      return fp.parseDocumentValue();
    }
    if (c == '|' || c == '>') return parseBlockScalar(raw, line, parent_indent, header_raw_index);
    if (c == '"' || c == '\'') {
      size_t i = 0;
      std::string out = parseQuotedAt(raw, i, line);
      while (i < raw.size() && (raw[i] == ' ' || raw[i] == '\t')) ++i;
      if (i < raw.size() && raw[i] != '#') fail(line, "unexpected characters after quoted scalar");
      return out;
    }
    return plainScalarValue(stripPlainComment(raw));
  }

  OrderedJson parseTaggedScalar(const std::string& raw, int line) {
    size_t sp = 0;
    while (sp < raw.size() && !std::isspace(static_cast<unsigned char>(raw[sp]))) ++sp;
    const std::string tag = raw.substr(0, sp);
    const std::string rest = ltrimAscii(std::string_view(raw).substr(sp));
    if (tag.starts_with("!!js")) {
      std::string source;
      if (!rest.empty() && (rest[0] == '"' || rest[0] == '\'')) {
        size_t i = 0;
        source = parseQuotedAt(rest, i, line);
        size_t j = i;
        while (j < rest.size() && (rest[j] == ' ' || rest[j] == '\t')) ++j;
        if (j < rest.size() && rest[j] != '#') fail(line, "unexpected characters after quoted !!js scalar");
      } else {
        source = stripPlainComment(rest);
      }
      if (source.empty()) fail(line, "!!js scalar requires an expression");
      return jsExprValue(std::move(source));
    }
    if (tag == "!!str") {
      if (!rest.empty() && (rest[0] == '"' || rest[0] == '\'')) {
        size_t i = 0;
        return parseQuotedAt(rest, i, line);
      }
      return stripPlainComment(rest);
    }
    fail(line, "unsupported YAML tag " + tag);
  }

  std::string gatherFlow(const std::string& first, int line, int header_raw_index) {
    std::string buf = first;
    size_t r = static_cast<size_t>(header_raw_index) + 1;
    size_t last = static_cast<size_t>(header_raw_index);
    while (flowDepth(buf) > 0 && r < raw_.size()) {
      buf.push_back('\n');
      buf += raw_[r];
      last = r;
      ++r;
    }
    if (flowDepth(buf) > 0) fail(line, "unterminated flow collection");
    while (pos_ < content_.size() && static_cast<size_t>(content_[pos_].raw_index) <= last) ++pos_;
    return buf;
  }

  OrderedJson parseBlockScalar(const std::string& header, int line, int parent_indent, int header_raw_index) {
    const char style = header[0];
    bool strip = false;
    bool keep = false;
    int explicit_indent = 0;
    for (size_t i = 1; i < header.size(); ++i) {
      const char c = header[i];
      if (c == '-') strip = true;
      else if (c == '+') keep = true;
      else if (c >= '1' && c <= '9') explicit_indent = c - '0';
      else if (c == ' ' || c == '#') break;
      else fail(line, "invalid block scalar header");
    }
    std::vector<std::string> collected;
    size_t r = static_cast<size_t>(header_raw_index) + 1;
    int content_indent = explicit_indent > 0 ? parent_indent + explicit_indent : -1;
    while (r < raw_.size()) {
      const std::string& ln = raw_[r];
      int indent = 0;
      while (indent < static_cast<int>(ln.size()) && ln[indent] == ' ') ++indent;
      const std::string t = trim(ln);
      if (t.empty()) {
        collected.emplace_back();
        ++r;
        continue;
      }
      if (indent <= parent_indent) break;
      if (content_indent < 0) content_indent = indent;
      if (indent < content_indent) break;
      collected.push_back(ln.substr(static_cast<size_t>(content_indent)));
      ++r;
    }
    while (pos_ < content_.size() && static_cast<size_t>(content_[pos_].raw_index) < r) ++pos_;
    size_t content_lines = collected.size();
    while (content_lines > 0 && collected[content_lines - 1].empty()) --content_lines;

    std::string text;
    if (style == '|') {
      for (size_t i = 0; i < content_lines; ++i) {
        if (i > 0) text.push_back('\n');
        text += collected[i];
      }
    } else {
      // YAML 折叠规则：more-indented 行（比块缩进多出的前导空格）前后保留换行，不折成空格。
      auto more_indented = [&](size_t i) {
        return !collected[i].empty() && (collected[i][0] == ' ' || collected[i][0] == '\t');
      };
      for (size_t i = 0; i < content_lines; ++i) {
        const std::string& cur = collected[i];
        if (i == 0) {
          text += cur;
        } else if (cur.empty() || collected[i - 1].empty() || more_indented(i) || more_indented(i - 1)) {
          text.push_back('\n');
          if (!cur.empty()) text += cur;
        } else {
          text.push_back(' ');
          text += cur;
        }
      }
    }
    if (strip) return text;
    if (content_lines > 0) text.push_back('\n');
    if (keep) text.append(collected.size() - content_lines, '\n');
    return text;
  }
};

}  // namespace

Result<EntryYamlDocument> parseEntryYamlDocument(std::string_view content) {
  try {
    EntryBlockParser parser(content);
    return parser.parse();
  } catch (const EntryParseFailure& failure) {
    return Error::make(ErrorDomain::Format, "CONFIG_PATCH_PARSE_FAILED", failure.message);
  } catch (const std::exception& e) {
    return Error::make(ErrorDomain::Format, "CONFIG_PATCH_PARSE_FAILED", std::string("YAML parse error: ") + e.what());
  }
}

}  // namespace dsh::compat::yaml
