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

}  // namespace dsh::compat::yaml
