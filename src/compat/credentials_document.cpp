#include "compat/credentials_document_internal.h"

#include "compat/credentials_yaml_internal.h"

#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dsh::compat::cred_doc {

CredentialsDocumentIssue issueAt(CredentialsIssueKind kind,
                                 std::optional<size_t> line = std::nullopt,
                                 std::optional<size_t> column = std::nullopt) {
  CredentialsDocumentIssue issue;
  issue.kind = kind;
  issue.line = line;
  issue.column = column;
  return issue;
}

CredentialsDocumentIssue entryIssueAt(std::string section,
                                      std::optional<std::string> key,
                                      std::optional<size_t> line = std::nullopt,
                                      std::optional<size_t> column = std::nullopt) {
  CredentialsDocumentIssue issue;
  issue.kind = CredentialsIssueKind::Entry;
  issue.section = std::move(section);
  issue.key = std::move(key);
  issue.line = line;
  issue.column = column;
  return issue;
}

// 去掉引号外的行尾注释并裁剪两端空白。
std::string stripYamlCommentAndTrim(std::string_view s) {
  bool in_dq = false, in_sq = false;
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (in_dq) {
      if (c == '\\' && i + 1 < s.size()) ++i;
      else if (c == '"') in_dq = false;
    } else if (in_sq) {
      if (c == '\'') {
        if (i + 1 < s.size() && s[i + 1] == '\'') ++i;
        else in_sq = false;
      }
    } else if (c == '"') {
      in_dq = true;
    } else if (c == '\'') {
      in_sq = true;
    } else if (c == '#' && (i == 0 || s[i - 1] == ' ' || s[i - 1] == '\t')) {
      return cred_yaml::trim(s.substr(0, i));
    }
  }
  return cred_yaml::trim(s);
}

bool isYamlNullScalar(std::string_view s) {
  const std::string t = cred_yaml::trim(s);
  if (t.empty() || t.front() == '"' || t.front() == '\'') return false;
  std::string low;
  low.reserve(t.size());
  for (char c : t) low.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
  return low == "null" || low == "~";
}

bool startsBlockScalar(std::string_view raw) {
  const std::string t = cred_yaml::trim(raw);
  return !t.empty() && (t.front() == '|' || t.front() == '>');
}

// 在引号与嵌套括号之外查找第一个指定分隔符。
size_t findFlowDelimiter(std::string_view s, char want, size_t start = 0) {
  int depth = 0;
  bool in_dq = false, in_sq = false;
  for (size_t i = start; i < s.size(); ++i) {
    const char c = s[i];
    if (in_dq) {
      if (c == '\\' && i + 1 < s.size()) ++i;
      else if (c == '"') in_dq = false;
      continue;
    }
    if (in_sq) {
      if (c == '\'') {
        if (i + 1 < s.size() && s[i + 1] == '\'') ++i;
        else in_sq = false;
      }
      continue;
    }
    if (c == '"') { in_dq = true; continue; }
    if (c == '\'') { in_sq = true; continue; }
    if (c == '{' || c == '[') { ++depth; continue; }
    if (c == '}' || c == ']') { if (depth > 0) --depth; continue; }
    if (depth == 0 && c == want) return i;
  }
  return std::string_view::npos;
}

// 流式 refs: {A: "1", B: "2"} 的逐项校验。
std::optional<CredentialsDocumentIssue> validateFlowRefs(std::string_view inner, size_t line_no) {
  std::unordered_set<std::string> seen;
  size_t pos = 0;
  while (pos <= inner.size()) {
    const size_t comma = findFlowDelimiter(inner, ',', pos);
    const std::string_view raw_item = inner.substr(
        pos, comma == std::string_view::npos ? inner.size() - pos : comma - pos);
    const std::string item = cred_yaml::trim(raw_item);
    if (!item.empty()) {
      const size_t colon = findFlowDelimiter(item, ':', 0);
      if (colon == std::string_view::npos) return issueAt(CredentialsIssueKind::Syntax, line_no, 1);
      const std::string key =
          cred_yaml::unquoteYamlScalar(cred_yaml::trim(std::string_view(item).substr(0, colon)));
      if (!seen.insert(key).second) return issueAt(CredentialsIssueKind::Syntax, line_no, 1);
      if (!CredentialStore::isValidRefName(key)) return entryIssueAt("refs", std::nullopt, line_no, 1);
      const std::string v = stripYamlCommentAndTrim(std::string_view(item).substr(colon + 1));
      const bool empty_quoted =
          !v.empty() && (v.front() == '"' || v.front() == '\'') &&
          cred_yaml::unquoteYamlScalar(v).empty();
      if (v.empty() || v.front() == '{' || v.front() == '[' || isYamlNullScalar(v) || empty_quoted) {
        return entryIssueAt("refs", key, line_no, 1);
      }
    }
    if (comma == std::string_view::npos) break;
    pos = comma + 1;
  }
  return std::nullopt;
}

// 返回拒绝原因；nullopt 表示文档可被本版本读取（不存在/空文档不在此处理）。
std::optional<CredentialsDocumentIssue> classifyDocument(std::string_view text) {
  struct DocLineView {
    size_t no = 0;
    size_t indent = 0;
    std::string_view text;
  };
  const std::vector<std::string> raw_lines = cred_yaml::splitDocumentLines(text);
  std::vector<DocLineView> lines;
  lines.reserve(raw_lines.size());
  for (size_t i = 0; i < raw_lines.size(); ++i) {
    const std::string& raw = raw_lines[i];
    size_t indent = 0;
    size_t tab_col = 0;
    bool tabbed = false;
    while (indent < raw.size() && (raw[indent] == ' ' || raw[indent] == '\t')) {
      if (raw[indent] == '\t' && !tabbed) {
        tabbed = true;
        tab_col = indent;
      }
      ++indent;
    }
    const std::string_view t(raw.data() + indent, raw.size() - indent);
    if (t.empty() || t.front() == '#') continue;  // 空行与注释行不参与缩进检查
    // YAML 不允许用制表符缩进内容。
    if (tabbed) return issueAt(CredentialsIssueKind::Syntax, i + 1, tab_col + 1);
    lines.push_back(DocLineView{i + 1, indent, t});
  }
  if (lines.empty()) return std::nullopt;

  struct TopEntry {
    std::string key;
    size_t idx = 0;
    size_t no = 0;
    std::string rest;
  };
  std::vector<TopEntry> tops;
  for (size_t i = 0; i < lines.size(); ++i) {
    if (lines[i].indent != 0) continue;
    const std::string_view t = lines[i].text;
    if (t == "---" || t == "...") continue;
    const size_t colon = cred_yaml::findYamlKeyColon(t);
    if (colon == std::string_view::npos) {
      if (tops.empty()) return issueAt(CredentialsIssueKind::Content);
      return issueAt(CredentialsIssueKind::Syntax, lines[i].no, 1);
    }
    std::string key = cred_yaml::unquoteYamlScalar(t.substr(0, colon));
    for (const auto& prev : tops) {
      if (prev.key == key) return issueAt(CredentialsIssueKind::Syntax, lines[i].no, 1);
    }
    tops.push_back(TopEntry{std::move(key), i, lines[i].no,
                            std::string(t.substr(colon + 1))});
  }
  if (tops.empty()) return std::nullopt;

  const TopEntry* version_top = nullptr;
  const TopEntry* refs_top = nullptr;
  const TopEntry* records_top = nullptr;
  for (const auto& top : tops) {
    if (top.key == "version") version_top = &top;
    else if (top.key == "refs") refs_top = &top;
    else if (top.key == "records") records_top = &top;
  }
  // 空文档之外必须带 version；无 version 的旧式平铺布局归为 content。
  if (version_top == nullptr) return issueAt(CredentialsIssueKind::Content);
  if (stripYamlCommentAndTrim(version_top->rest) != "1") {
    return issueAt(CredentialsIssueKind::Version);
  }

  auto sectionEnd = [&](size_t top_idx) {
    for (const auto& top : tops) {
      if (top.idx > top_idx) return top.idx;
    }
    return lines.size();
  };

  auto processRefs = [&](const TopEntry& top) -> std::optional<CredentialsDocumentIssue> {
    const std::string inline_value = stripYamlCommentAndTrim(top.rest);
    if (!inline_value.empty() && inline_value != "{}" && !isYamlNullScalar(inline_value)) {
      if (inline_value.front() != '{' || inline_value.back() != '}') {
        return issueAt(CredentialsIssueKind::Content);
      }
      return validateFlowRefs(
          std::string_view(inline_value).substr(1, inline_value.size() - 2), top.no);
    }
    const size_t start = top.idx + 1;
    const size_t end = sectionEnd(top.idx);
    size_t entry_indent = 0;
    bool seen_entry = false;
    std::unordered_set<std::string> seen_keys;
    for (size_t i = start; i < end; ++i) {
      const auto& ln = lines[i];
      if (!seen_entry) {
        entry_indent = ln.indent;
        seen_entry = true;
      }
      if (ln.indent > entry_indent) continue;
      if (ln.text.front() == '-') return issueAt(CredentialsIssueKind::Content);
      const size_t colon = cred_yaml::findYamlKeyColon(ln.text);
      if (colon == std::string_view::npos) {
        return issueAt(CredentialsIssueKind::Syntax, ln.no, ln.indent + 1);
      }
      const std::string key = cred_yaml::unquoteYamlScalar(ln.text.substr(0, colon));
      if (!seen_keys.insert(key).second) {
        return issueAt(CredentialsIssueKind::Syntax, ln.no, ln.indent + 1);
      }
      // 名称不合规时可能本身就是秘密，只报告位置，不回显名称。
      if (!CredentialStore::isValidRefName(key)) {
        return entryIssueAt("refs", std::nullopt, ln.no, ln.indent + 1);
      }
      const std::string_view vraw = ln.text.substr(colon + 1);
      if (startsBlockScalar(vraw)) {
        bool has_content = false;
        for (size_t k = i + 1; k < end && lines[k].indent > entry_indent; ++k) {
          if (!lines[k].text.empty() && lines[k].text.front() != '#') {
            has_content = true;
            break;
          }
        }
        if (!has_content) return entryIssueAt("refs", key, ln.no, ln.indent + 1);
        continue;
      }
      const std::string v = stripYamlCommentAndTrim(vraw);
      const bool empty_quoted =
          !v.empty() && (v.front() == '"' || v.front() == '\'') &&
          cred_yaml::unquoteYamlScalar(v).empty();
      if (v.empty() || v.front() == '{' || v.front() == '[' || isYamlNullScalar(v) || empty_quoted) {
        return entryIssueAt("refs", key, ln.no, ln.indent + 1);
      }
    }
    return std::nullopt;
  };

  auto processRecords = [&](const TopEntry& top) -> std::optional<CredentialsDocumentIssue> {
    const std::string inline_value = stripYamlCommentAndTrim(top.rest);
    if (!inline_value.empty() && inline_value != "{}" && !isYamlNullScalar(inline_value)) {
      if (inline_value.front() == '{' && inline_value.back() == '}') {
        // 流式 records 的深层结构不在此复刻 YAML 语法；不误报为拒绝，交由读取路径按需处理。
        return std::nullopt;
      }
      return issueAt(CredentialsIssueKind::Content);
    }
    const size_t start = top.idx + 1;
    const size_t end = sectionEnd(top.idx);
    size_t rec_indent = 0;
    bool seen_rec = false;
    std::unordered_set<std::string> seen_keys;
    for (size_t i = start; i < end;) {
      const auto& ln = lines[i];
      if (!seen_rec) {
        rec_indent = ln.indent;
        seen_rec = true;
      }
      if (ln.indent != rec_indent) {
        ++i;
        continue;
      }
      if (ln.text.front() == '-') return issueAt(CredentialsIssueKind::Content);
      const size_t colon = cred_yaml::findYamlKeyColon(ln.text);
      if (colon == std::string_view::npos) {
        return issueAt(CredentialsIssueKind::Syntax, ln.no, ln.indent + 1);
      }
      const std::string key = cred_yaml::unquoteYamlScalar(ln.text.substr(0, colon));
      if (!seen_keys.insert(key).second) {
        return issueAt(CredentialsIssueKind::Syntax, ln.no, ln.indent + 1);
      }
      if (!CredentialStore::isValidRecordKey(key)) {
        return entryIssueAt("records", std::nullopt, ln.no, ln.indent + 1);
      }
      size_t block_end = i + 1;
      while (block_end < end && lines[block_end].indent > rec_indent) ++block_end;
      if (block_end == i + 1) {
        return entryIssueAt("records", key, ln.no, ln.indent + 1);  // 记录必须是映射
      }
      const size_t field_indent = lines[i + 1].indent;
      bool has_kind = false;
      bool has_payload = false;
      bool has_key_field = false;
      bool has_env_field = false;
      std::string kind;
      std::unordered_set<std::string> seen_fields;
      for (size_t k = i + 1; k < block_end; ++k) {
        const auto& fl = lines[k];
        if (fl.indent != field_indent) continue;
        const size_t fcolon = cred_yaml::findYamlKeyColon(fl.text);
        if (fcolon == std::string_view::npos) {
          return issueAt(CredentialsIssueKind::Syntax, fl.no, fl.indent + 1);
        }
        const std::string fname = cred_yaml::unquoteYamlScalar(fl.text.substr(0, fcolon));
        if (!seen_fields.insert(fname).second) {
          return issueAt(CredentialsIssueKind::Syntax, fl.no, fl.indent + 1);
        }
        if (fname != "kind" && fname != "key" && fname != "env" && fname != "payload") {
          return entryIssueAt("records", key, fl.no, fl.indent + 1);
        }
        const std::string_view fraw = fl.text.substr(fcolon + 1);
        const std::string fval = stripYamlCommentAndTrim(fraw);
        if (fname == "kind") {
          const bool empty_quoted =
              !fval.empty() && (fval.front() == '"' || fval.front() == '\'') &&
              cred_yaml::unquoteYamlScalar(fval).empty();
          if (startsBlockScalar(fraw) || fval.empty() || fval.front() == '{' ||
              fval.front() == '[' || isYamlNullScalar(fval) || empty_quoted) {
            return entryIssueAt("records", key, fl.no, fl.indent + 1);
          }
          has_kind = true;
          kind = cred_yaml::unquoteYamlScalar(fval);
        } else if (fname == "key") {
          has_key_field = true;
          const bool empty_quoted =
              !fval.empty() && (fval.front() == '"' || fval.front() == '\'') &&
              cred_yaml::unquoteYamlScalar(fval).empty();
          if (startsBlockScalar(fraw) || fval.empty() || fval.front() == '{' ||
              fval.front() == '[' || isYamlNullScalar(fval) || empty_quoted) {
            return entryIssueAt("records", key, fl.no, fl.indent + 1);
          }
        } else if (fname == "payload") {
          has_payload = true;
        } else if (fname == "env") {
          has_env_field = true;
          if (startsBlockScalar(fraw)) {
            return entryIssueAt("records", key, fl.no, fl.indent + 1);
          }
          if (!fval.empty()) {
            if (fval == "{}") continue;
            if (fval.front() == '{' && fval.back() == '}') continue;  // 流式 env 视作映射
            return entryIssueAt("records", key, fl.no, fl.indent + 1);
          }
          size_t env_end = k + 1;
          while (env_end < block_end && lines[env_end].indent > field_indent) ++env_end;
          if (env_end == k + 1) {
            return entryIssueAt("records", key, fl.no, fl.indent + 1);  // null 不是映射
          }
          const size_t env_indent = lines[k + 1].indent;
          for (size_t e = k + 1; e < env_end; ++e) {
            if (lines[e].indent != env_indent) continue;
            const size_t ecolon = cred_yaml::findYamlKeyColon(lines[e].text);
            if (ecolon == std::string_view::npos) {
              return issueAt(CredentialsIssueKind::Syntax, lines[e].no, lines[e].indent + 1);
            }
            const std::string ename =
                cred_yaml::unquoteYamlScalar(lines[e].text.substr(0, ecolon));
            if (!CredentialStore::isValidRefName(ename)) {
              return entryIssueAt("records", key, lines[e].no, lines[e].indent + 1);
            }
            const std::string_view eraw = lines[e].text.substr(ecolon + 1);
            const std::string eval = stripYamlCommentAndTrim(eraw);
            const bool empty_quoted =
                !eval.empty() && (eval.front() == '"' || eval.front() == '\'') &&
                cred_yaml::unquoteYamlScalar(eval).empty();
            if (startsBlockScalar(eraw) || eval.empty() || eval.front() == '{' ||
                eval.front() == '[' || isYamlNullScalar(eval) || empty_quoted) {
              return entryIssueAt("records", key, lines[e].no, lines[e].indent + 1);
            }
          }
        }
      }
      if (!has_kind) return entryIssueAt("records", key, ln.no, ln.indent + 1);
      if (kind != "grant" && kind != "api-key") {
        return entryIssueAt("records", key, ln.no, ln.indent + 1);
      }
      if (kind == "grant" && !has_payload) {
        return entryIssueAt("records", key, ln.no, ln.indent + 1);
      }
      if (kind == "grant" && (has_key_field || has_env_field)) {
        return entryIssueAt("records", key, ln.no, ln.indent + 1);
      }
      if (kind == "api-key" && has_payload) {
        return entryIssueAt("records", key, ln.no, ln.indent + 1);
      }
      i = block_end;
    }
    return std::nullopt;
  };

  if (refs_top != nullptr) {
    if (auto issue = processRefs(*refs_top)) return issue;
  }
  if (records_top != nullptr) {
    if (auto issue = processRecords(*records_top)) return issue;
  }
  return std::nullopt;
}

// 按当前平台命令行引号规则切出参数，保留各参数原样拼写。
#if defined(_WIN32)
std::vector<std::wstring> splitCommandLine(std::wstring_view cmd) {
  std::vector<std::wstring> out;
  size_t i = 0;
  while (i < cmd.size()) {
    while (i < cmd.size() && (cmd[i] == L' ' || cmd[i] == L'\t' || cmd[i] == L'\n' || cmd[i] == L'\r')) ++i;
    if (i >= cmd.size()) break;
    const size_t start = i;
    bool in_quotes = false;
    while (i < cmd.size()) {
      const wchar_t c = cmd[i];
      if (c == L'\\') {
        size_t backslashes = 0;
        while (i < cmd.size() && cmd[i] == L'\\') { ++backslashes; ++i; }
        if (i < cmd.size() && cmd[i] == L'"') {
          if (backslashes % 2 == 0) in_quotes = !in_quotes;
          ++i;
        }
        continue;
      }
      if (c == L'"') {
        in_quotes = !in_quotes;
        ++i;
        continue;
      }
      if ((c == L' ' || c == L'\t') && !in_quotes) break;
      ++i;
    }
    out.push_back(std::wstring(cmd.substr(start, i - start)));
  }
  return out;
}
#else
std::vector<std::wstring> splitCommandLine(std::wstring_view cmd) {
  std::vector<std::wstring> out;
  const auto isSpace = [](wchar_t c) { return c == L' ' || c == L'\t' || c == L'\n' || c == L'\r'; };
  size_t i = 0;
  while (i < cmd.size()) {
    while (i < cmd.size() && isSpace(cmd[i])) ++i;
    if (i >= cmd.size()) break;
    const size_t start = i;
    while (i < cmd.size()) {
      const wchar_t c = cmd[i];
      if (isSpace(c)) break;
      if (c == L'\\') {
        i += (i + 1 < cmd.size()) ? 2 : 1;
      } else if (c == L'\'') {
        ++i;
        while (i < cmd.size() && cmd[i] != L'\'') ++i;
        if (i < cmd.size()) ++i;
      } else if (c == L'"') {
        ++i;
        while (i < cmd.size() && cmd[i] != L'"') {
          if (cmd[i] == L'\\' && i + 1 < cmd.size()) ++i;
          ++i;
        }
        if (i < cmd.size()) ++i;
      } else {
        ++i;
      }
    }
    out.push_back(std::wstring(cmd.substr(start, i - start)));
  }
  return out;
}
#endif

}  // namespace dsh::compat::cred_doc
