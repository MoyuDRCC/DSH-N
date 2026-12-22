#include "compat/credentials_yaml_internal.h"

#include "base/utf.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <optional>

namespace dsh::compat::cred_yaml {

namespace {

void renderYamlJsonValue(std::vector<std::string>& out,
                         size_t indent,
                         std::optional<std::string_view> key,
                         const nlohmann::json& val) {
  const std::string pad(indent, ' ');
  // 用 optional 区分「数组项无键」与「键就是空字符串」，空键不能被渲染成数组项
  const bool has_key = key.has_value();
  const std::string prefix = has_key ? (pad + formatYamlRefKey(*key) + ": ") : (pad + "- ");
  if (val.is_null()) {
    out.push_back(prefix + "null");
  } else if (val.is_boolean()) {
    out.push_back(prefix + (val.get<bool>() ? "true" : "false"));
  } else if (val.is_number_unsigned()) {
    // 必须先判 unsigned：nlohmann 的 is_number_integer() 对无符号也为真，uint64>INT64_MAX 会被转成 -1
    out.push_back(prefix + std::to_string(val.get<uint64_t>()));
  } else if (val.is_number_integer()) {
    out.push_back(prefix + std::to_string(val.get<int64_t>()));
  } else if (val.is_number_float()) {
    out.push_back(prefix + val.dump());
  } else if (val.is_string()) {
    out.push_back(prefix + quoteYamlDouble(val.get_ref<const std::string&>()));
  } else if (val.is_array()) {
    if (val.empty()) {
      out.push_back(prefix + "[]");
      return;
    }
    if (has_key) out.push_back(pad + formatYamlRefKey(*key) + ":");
    else out.push_back(pad + "-");
    for (const auto& item : val) {
      renderYamlJsonValue(out, indent + 2, std::nullopt, item);
    }
  } else if (val.is_object()) {
    if (val.empty()) {
      out.push_back(prefix + "{}");
      return;
    }
    if (has_key) out.push_back(pad + formatYamlRefKey(*key) + ":");
    else out.push_back(pad + "-");
    std::vector<std::string> keys;
    keys.reserve(val.size());
    for (auto it = val.begin(); it != val.end(); ++it) keys.push_back(it.key());
    std::sort(keys.begin(), keys.end(), [](const std::string& a, const std::string& b) {
      if (a == "version" && b != "version") return true;
      if (b == "version" && a != "version") return false;
      return a < b;
    });
    for (const auto& k : keys) {
      renderYamlJsonValue(out, indent + 2, k, val.at(k));
    }
  }
}

nlohmann::json parseYamlScalarValue(std::string_view raw_val, bool was_quoted) {
  if (was_quoted) return std::string(raw_val);
  if (raw_val == "true") return true;
  if (raw_val == "false") return false;
  if (raw_val == "null" || raw_val == "~") return nullptr;
  if (raw_val == "{}") return nlohmann::json::object();
  if (raw_val == "[]") return nlohmann::json::array();
  if (!raw_val.empty() && ((raw_val.front() >= '0' && raw_val.front() <= '9') || raw_val.front() == '-')) {
    try {
      size_t idx = 0;
      const int64_t iv = std::stoll(std::string(raw_val), &idx);
      if (idx == raw_val.size()) return iv;
    } catch (...) {
    }
    if (raw_val.front() != '-') {
      try {
        size_t idx = 0;
        const unsigned long long uv = std::stoull(std::string(raw_val), &idx);
        if (idx == raw_val.size()) return uv;
      } catch (...) {
      }
    }
    try {
      size_t idx = 0;
      const double dv = std::stod(std::string(raw_val), &idx);
      if (idx == raw_val.size() && std::isfinite(dv)) return dv;
    } catch (...) {
    }
  }
  return std::string(raw_val);
}

// 剥离未加引号值尾部的 # 注释后判断是否为空值头
std::string stripUnquotedTrailingComment(std::string_view raw_v, bool& out_was_quoted) {
  const std::string trimmed = trim(raw_v);
  if (trimmed.empty()) {
    out_was_quoted = false;
    return {};
  }
  out_was_quoted = (trimmed.front() == '"' || trimmed.front() == '\'');
  if (out_was_quoted) return unquoteYamlScalar(trimmed);
  if (trimmed.front() == '#') return {};
  return unquoteYamlScalar(trimmed);
}

// 递归解析缩进 YAML 子块（对象 / 数组 / 对象数组 / 标量），供嵌套 grant payload 互通读写
nlohmann::json parseYamlBlockToJson(const std::vector<std::string>& lines,
                                    size_t& idx,
                                    size_t min_indent) {
  nlohmann::json obj = nlohmann::json::object();
  nlohmann::json arr = nlohmann::json::array();
  bool is_arr = false;
  bool determined = false;
  size_t block_indent = 0;

  while (idx < lines.size()) {
    const std::string& line = lines[idx];
    size_t indent = 0;
    while (indent < line.size() && line[indent] == ' ') ++indent;
    std::string_view t = std::string_view(line).substr(indent);
    if (t.empty() || t.front() == '#') {
      ++idx;
      continue;
    }
    if (indent < min_indent) break;
    if (!determined) {
      block_indent = indent;
      is_arr = t.starts_with("- ") || t == "-";
      if (!is_arr && findYamlKeyColon(t) == std::string_view::npos) {
        ++idx;
        bool sq = false;
        const size_t parent_ind = min_indent > 0 ? (min_indent - 1) : 0;
        const std::string sval = consumeYamlScalarWithContinuations(lines, idx, parent_ind, t, sq);
        return parseYamlScalarValue(sval, sq);
      }
      determined = true;
    }
    if (indent != block_indent) break;

    if (is_arr) {
      if (!t.starts_with("-")) break;
      const std::string rest_raw = (t.size() >= 2 && t[1] == ' ') ? trim(t.substr(2)) : std::string{};
      bool quoted = false;
      const std::string rest_probe = stripUnquotedTrailingComment(rest_raw, quoted);
      ++idx;
      const size_t inline_colon = findYamlKeyColon(rest_raw);
      const bool looks_like_inline_map =
          !rest_raw.empty() && inline_colon != std::string_view::npos &&
          (inline_colon + 1 == rest_raw.size() || rest_raw[inline_colon + 1] == ' ' || rest_raw[inline_colon + 1] == '\t');
      if (rest_probe.empty() && !quoted) {
        arr.push_back(parseYamlBlockToJson(lines, idx, block_indent + 1));
      } else if (looks_like_inline_map) {
        nlohmann::json item_obj = nlohmann::json::object();
        const std::string k = unquoteYamlScalar(std::string_view(rest_raw).substr(0, inline_colon));
        bool vq = false;
        const std::string_view vtail = std::string_view(rest_raw).substr(inline_colon + 1);
        const std::string vv = consumeYamlScalarWithContinuations(lines, idx, block_indent + 2, vtail, vq);
        item_obj[k] = (vv.empty() && !vq) ? parseYamlBlockToJson(lines, idx, block_indent + 3)
                                          : parseYamlScalarValue(vv, vq);
        nlohmann::json extra = parseYamlBlockToJson(lines, idx, block_indent + 2);
        if (extra.is_object()) {
          for (auto it = extra.begin(); it != extra.end(); ++it) item_obj[it.key()] = std::move(it.value());
        }
        arr.push_back(std::move(item_obj));
      } else {
        const std::string full_val = consumeYamlScalarWithContinuations(lines, idx, block_indent, rest_raw, quoted);
        arr.push_back(parseYamlScalarValue(full_val, quoted));
      }
      continue;
    }

    auto kv = splitYamlKeyValue(t);
    if (!kv.has_value()) {
      ++idx;
      continue;
    }
    const size_t colon = findYamlKeyColon(t);
    const std::string_view tail = (colon != std::string_view::npos) ? t.substr(colon + 1) : std::string_view{};
    ++idx;
    bool quoted = false;
    const std::string val_str = consumeYamlScalarWithContinuations(lines, idx, block_indent, tail, quoted);
    if (val_str.empty() && !quoted) {
      obj[kv->first] = parseYamlBlockToJson(lines, idx, block_indent + 1);
    } else {
      obj[kv->first] = parseYamlScalarValue(val_str, quoted);
    }
  }
  return is_arr ? arr : obj;
}

std::vector<std::string> renderGrantJsonBlock(std::string_view key,
                                              const nlohmann::json& payload,
                                              size_t rec_indent = 2) {
  const size_t base_ind = rec_indent > 0 ? rec_indent : 2;
  const std::string pad(base_ind, ' ');
  const std::string child_pad(base_ind + 2, ' ');
  std::vector<std::string> block;
  block.push_back(pad + formatYamlRefKey(key) + ":");
  block.push_back(child_pad + "kind: grant");
  renderYamlJsonValue(block, base_ind + 2, "payload", payload);
  return block;
}

}  // namespace

// api-key 记录：kind: api-key + key: "<secret>" + 可选 env 映射（对齐 credentials-local 的 ApiKeyRecord 形状）
std::vector<std::string> renderApiKeyRecordBlockFull(std::string_view key,
                                                     const std::optional<std::string>& secret,
                                                     const std::vector<std::pair<std::string, std::string>>& env,
                                                     size_t rec_indent) {
  const size_t base_ind = rec_indent > 0 ? rec_indent : 2;
  const std::string pad(base_ind, ' ');
  const std::string child_pad(base_ind + 2, ' ');
  std::vector<std::string> block;
  block.push_back(pad + formatYamlRefKey(key) + ":");
  block.push_back(child_pad + "kind: api-key");
  if (secret.has_value()) block.push_back(child_pad + "key: " + quoteYamlDouble(*secret));
  if (!env.empty()) {
    nlohmann::json env_json = nlohmann::json::object();
    for (const auto& kv : env) env_json[kv.first] = kv.second;
    renderYamlJsonValue(block, base_ind + 2, "env", env_json);
  }
  return block;
}

std::vector<std::string> renderApiKeyRecordBlockEx(std::string_view key, std::string_view secret,
                                                   const std::vector<std::pair<std::string, std::string>>& env,
                                                   size_t rec_indent) {
  return renderApiKeyRecordBlockFull(key, std::string(secret), env, rec_indent);
}

std::vector<std::string> renderApiKeyRecordBlock(std::string_view key, std::string_view secret,
                                                 size_t rec_indent) {
  return renderApiKeyRecordBlockEx(key, secret, {}, rec_indent);
}

namespace {

// YAML 转义辅助：十六进制位与码点转 UTF-8
int yamlHexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

void yamlAppendUtf8(std::string& out, uint32_t cp) {
  if (cp <= 0x7Fu) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FFu) {
    out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else if (cp <= 0xFFFFu) {
    out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else if (cp <= 0x10FFFFu) {
    out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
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

std::string unquoteYamlScalar(std::string_view raw) {
  std::string s = trim(raw);
  if (s.empty()) return {};
  if (s.front() == '"') {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 1; i < s.size(); ++i) {
      if (s[i] == '\\' && i + 1 < s.size()) {
        const char next = s[++i];
        switch (next) {
          case '0': out.push_back('\0'); break;
          case 'a': out.push_back('\a'); break;
          case 'b': out.push_back('\b'); break;
          case 't': out.push_back('\t'); break;
          case 'n': out.push_back('\n'); break;
          case 'v': out.push_back('\v'); break;
          case 'f': out.push_back('\f'); break;
          case 'r': out.push_back('\r'); break;
          case 'e': out.push_back('\x1B'); break;
          case ' ': out.push_back(' '); break;
          case '"': out.push_back('"'); break;
          case '/': out.push_back('/'); break;
          case '\\': out.push_back('\\'); break;
          case 'N': out.append("\xC2\x85"); break;
          case '_': out.append("\xC2\xA0"); break;
          case 'L': out.append("\xE2\x80\xA8"); break;
          case 'P': out.append("\xE2\x80\xA9"); break;
          case 'x': case 'u': case 'U': {
            const size_t digits = (next == 'x') ? 2u : (next == 'u' ? 4u : 8u);
            bool ok = i + digits < s.size();
            uint32_t cp = 0;
            for (size_t k = 1; ok && k <= digits; ++k) {
              const int hv = yamlHexDigit(s[i + k]);
              if (hv < 0) ok = false;
              else cp = (cp << 4) | static_cast<uint32_t>(hv);
            }
            if (!ok) { out.push_back(next); break; }
            i += digits;
            // 代理对：高代理后紧跟 \u 低代理时合并为一个码点
            if (cp >= 0xD800u && cp <= 0xDBFFu && i + 6 < s.size() && s[i + 1] == '\\' && s[i + 2] == 'u') {
              uint32_t low = 0;
              bool ok2 = true;
              for (size_t k = 3; k <= 6; ++k) {
                const int hv = yamlHexDigit(s[i + k]);
                if (hv < 0) { ok2 = false; break; }
                low = (low << 4) | static_cast<uint32_t>(hv);
              }
              if (ok2 && low >= 0xDC00u && low <= 0xDFFFu) {
                cp = 0x10000u + ((cp - 0xD800u) << 10) + (low - 0xDC00u);
                i += 6;
              }
            }
            yamlAppendUtf8(out, cp);
            break;
          }
          default: out.push_back(next);
        }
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

std::string quoteYamlDouble(std::string_view val) {
  std::string out;
  out.reserve(val.size() + 2);
  out.push_back('"');
  for (char ch : val) {
    const unsigned char c = static_cast<unsigned char>(ch);
    switch (c) {
      case '\\': out.append("\\\\"); break;
      case '"': out.append("\\\""); break;
      case '\n': out.append("\\n"); break;
      case '\r': out.append("\\r"); break;
      case '\t': out.append("\\t"); break;
      case '\0': out.append("\\0"); break;
      case '\a': out.append("\\a"); break;
      case '\b': out.append("\\b"); break;
      case '\v': out.append("\\v"); break;
      case '\f': out.append("\\f"); break;
      case 0x1B: out.append("\\e"); break;
      default:
        if (c < 0x20 || c == 0x7F) {
          out.append("\\x");
          out.push_back("0123456789ABCDEF"[c >> 4]);
          out.push_back("0123456789ABCDEF"[c & 0x0F]);
        } else {
          out.push_back(ch);
        }
    }
  }
  out.push_back('"');
  return out;
}

std::string formatYamlRefKey(std::string_view ref) {
  if (ref.empty()) return quoteYamlDouble(ref);
  const unsigned char first = static_cast<unsigned char>(ref.front());
  if (first == '@' || first == '*' || first == '|' || first == '>' || first == '%' || first == '`' ||
      first == '&' || first == '!' || first == '?' || first == '-' || first == '+' || first == '.' ||
      (first >= '0' && first <= '9') || first == '[' || first == ']' || first == '{' || first == '}' ||
      first == ',' || first == '~' || first == '#' || first == '\'' || first == '"' || first == '\\' ||
      first == ' ' || first == '\t' || first < 0x20 || first == 0x7F) {
    return quoteYamlDouble(ref);
  }
  for (unsigned char c : ref) {
    if (c == ':' || c == '#' || c == ' ' || c == '\t' || c == '"' || c == '\'' || c == '\\' ||
        c == '[' || c == ']' || c == '{' || c == '}' || c == ',' || c < 0x20 || c == 0x7F) {
      return quoteYamlDouble(ref);
    }
  }
  std::string low;
  low.reserve(ref.size());
  for (unsigned char c : ref) low.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c));
  if (low == "null" || low == "true" || low == "false" || low == "yes" || low == "no" ||
      low == "on" || low == "off") {
    return quoteYamlDouble(ref);
  }
  return std::string(ref);
}

bool isTopLevelSectionHeader(std::string_view t, std::string_view name) {
  if (!t.starts_with(name) || t.size() <= name.size() || t[name.size()] != ':') return false;
  std::string_view rest = t.substr(name.size() + 1);
  size_t i = 0;
  while (i < rest.size() && (rest[i] == ' ' || rest[i] == '\t')) ++i;
  rest.remove_prefix(i);
  if (rest.starts_with("{}")) {
    rest.remove_prefix(2);
    size_t k = 0;
    while (k < rest.size() && (rest[k] == ' ' || rest[k] == '\t')) ++k;
    rest.remove_prefix(k);
  }
  return rest.empty() || rest.front() == '#';
}

size_t findYamlKeyColon(std::string_view trimmed) {
  if (trimmed.empty()) return std::string_view::npos;
  if (trimmed.front() == '"') {
    for (size_t i = 1; i < trimmed.size(); ++i) {
      if (trimmed[i] == '\\' && i + 1 < trimmed.size()) {
        ++i;
      } else if (trimmed[i] == '"') {
        size_t j = i + 1;
        while (j < trimmed.size() && (trimmed[j] == ' ' || trimmed[j] == '\t')) ++j;
        if (j < trimmed.size() && trimmed[j] == ':' &&
            (j + 1 == trimmed.size() || trimmed[j + 1] == ' ' || trimmed[j + 1] == '\t')) {
          return j;
        }
        return std::string_view::npos;
      }
    }
    return std::string_view::npos;
  }
  if (trimmed.front() == '\'') {
    for (size_t i = 1; i < trimmed.size(); ++i) {
      if (trimmed[i] == '\'' && i + 1 < trimmed.size() && trimmed[i + 1] == '\'') {
        ++i;
      } else if (trimmed[i] == '\'') {
        size_t j = i + 1;
        while (j < trimmed.size() && (trimmed[j] == ' ' || trimmed[j] == '\t')) ++j;
        if (j < trimmed.size() && trimmed[j] == ':' &&
            (j + 1 == trimmed.size() || trimmed[j + 1] == ' ' || trimmed[j + 1] == '\t')) {
          return j;
        }
        return std::string_view::npos;
      }
    }
    return std::string_view::npos;
  }
  for (size_t i = 0; i < trimmed.size(); ++i) {
    if (trimmed[i] == '#' && (i == 0 || trimmed[i - 1] == ' ' || trimmed[i - 1] == '\t')) break;
    if (trimmed[i] == ':' && (i + 1 == trimmed.size() || trimmed[i + 1] == ' ' || trimmed[i + 1] == '\t')) {
      return i;
    }
  }
  return std::string_view::npos;
}

std::optional<std::pair<std::string, std::string>> splitYamlKeyValue(std::string_view trimmed) {
  const size_t colon = findYamlKeyColon(trimmed);
  if (colon == std::string_view::npos) return std::nullopt;
  return std::make_pair(unquoteYamlScalar(trimmed.substr(0, colon)),
                        unquoteYamlScalar(trimmed.substr(colon + 1)));
}

size_t findYamlEntryContinuationEnd(const std::vector<std::string>& lines,
                                    size_t start_next,
                                    size_t entry_indent) {
  size_t j = start_next;
  while (j < lines.size()) {
    size_t ind = 0;
    while (ind < lines[j].size() && lines[j][ind] == ' ') ++ind;
    if (ind == lines[j].size()) {
      size_t k = j + 1;
      while (k < lines.size() && trim(lines[k]).empty()) ++k;
      if (k >= lines.size()) break;
      size_t kind = 0;
      while (kind < lines[k].size() && lines[k][kind] == ' ') ++kind;
      if (kind <= entry_indent) break;
      j = k;
      continue;
    }
    if (ind <= entry_indent) break;
    ++j;
  }
  return j;
}

std::vector<std::string> splitDocumentLines(std::string_view text) {
  text = utf::stripUtf8Bom(text);
  std::vector<std::string> lines;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t end = text.find('\n', pos);
    if (end == std::string_view::npos) end = text.size();
    std::string line(text.substr(pos, end - pos));
    if (!line.empty() && line.back() == '\r') line.pop_back();
    lines.push_back(std::move(line));
    pos = end + 1;
  }
  return lines;
}

std::string consumeYamlScalarWithContinuations(const std::vector<std::string>& lines,
                                               size_t& idx,
                                               size_t parent_indent,
                                               std::string_view raw_tail,
                                               bool& out_was_quoted,
                                               bool allow_next_line_scalar) {
  std::string first_trimmed = trim(raw_tail);
  out_was_quoted = false;
  if (first_trimmed.empty() || first_trimmed.front() == '#') {
    if (!allow_next_line_scalar) return {};
    size_t probe = idx;
    while (probe < lines.size()) {
      size_t ind = 0;
      while (ind < lines[probe].size() && lines[probe][ind] == ' ') ++ind;
      std::string_view rest = std::string_view(lines[probe]).substr(ind);
      if (rest.empty() || rest.front() == '#') {
        ++probe;
        continue;
      }
      if (ind <= parent_indent) return {};
      idx = probe + 1;
      first_trimmed = trim(rest);
      break;
    }
    if (first_trimmed.empty() || first_trimmed.front() == '#') return {};
  }

  // 1) 块标量 | / >
  bool block_header_ok = false;
  char block_chomp = '\0';
  size_t explicit_indent_delta = 0;
  if (first_trimmed.front() == '|' || first_trimmed.front() == '>') {
    std::string_view hdr = first_trimmed;
    for (size_t hi = 1; hi < hdr.size(); ++hi) {
      if (hdr[hi] == '#' && (hdr[hi - 1] == ' ' || hdr[hi - 1] == '\t')) {
        hdr = hdr.substr(0, hi);
        break;
      }
    }
    const std::string hdr_t = trim(hdr);
    block_header_ok = true;
    for (size_t hi = 1; hi < hdr_t.size(); ++hi) {
      const char ch = hdr_t[hi];
      if ((ch == '-' || ch == '+') && block_chomp == '\0') {
        block_chomp = ch;
      } else if (ch >= '1' && ch <= '9' && explicit_indent_delta == 0) {
        explicit_indent_delta = static_cast<size_t>(ch - '0');
      } else {
        block_header_ok = false;
        break;
      }
    }
  }
  if (block_header_ok) {
    out_was_quoted = true;
    const bool folded = (first_trimmed.front() == '>');
    std::string acc;
    size_t content_indent = explicit_indent_delta > 0 ? (parent_indent + explicit_indent_delta) : 0;
    size_t trailing_blank_lines = 0;
    bool prev_more_indented = false;
    while (idx < lines.size()) {
      const std::string& ln = lines[idx];
      size_t ind = 0;
      while (ind < ln.size() && ln[ind] == ' ') ++ind;
      if (ind == ln.size() && (content_indent == 0 || ind <= content_indent)) {
        ++trailing_blank_lines;
        ++idx;
        continue;
      }
      if (ind <= parent_indent) break;
      if (content_indent == 0) content_indent = ind;
      const bool cur_more_indented =
          (ind > content_indent) || (ind == content_indent && content_indent < ln.size() && ln[content_indent] == '\t');
      if (!acc.empty()) {
        if (!folded || prev_more_indented || cur_more_indented) {
          acc.append(trailing_blank_lines + 1, '\n');
        } else if (trailing_blank_lines > 0) {
          acc.append(trailing_blank_lines, '\n');
        } else {
          acc.push_back(' ');
        }
      } else if (trailing_blank_lines > 0) {
        acc.append(trailing_blank_lines, '\n');
      }
      trailing_blank_lines = 0;
      prev_more_indented = cur_more_indented;
      const size_t cut = std::min(ind, content_indent);
      acc.append(std::string_view(ln).substr(cut));
      ++idx;
    }
    if (block_chomp == '-') {
      while (!acc.empty() && acc.back() == '\n') acc.pop_back();
    } else if (block_chomp == '+') {
      if (!acc.empty()) acc.push_back('\n');
      acc.append(trailing_blank_lines, '\n');
    } else {
      if (!acc.empty()) acc.push_back('\n');
    }
    return acc;
  }

  // 2) 双引号或单引号标量（含折行续行）
  if (first_trimmed.front() == '"' || first_trimmed.front() == '\'') {
    out_was_quoted = true;
    const char q = first_trimmed.front();
    auto hasClosingQuote = [q](std::string_view s) {
      for (size_t i = 1; i < s.size(); ++i) {
        if (q == '"' && s[i] == '\\' && i + 1 < s.size()) {
          ++i;
          continue;
        }
        if (q == '\'' && s[i] == '\'' && i + 1 < s.size() && s[i + 1] == '\'') {
          ++i;
          continue;
        }
        if (s[i] == q) return true;
      }
      return false;
    };
    std::string combined = first_trimmed;
    bool prev_was_blank = false;
    while (!hasClosingQuote(combined) && idx < lines.size()) {
      const std::string& ln = lines[idx];
      size_t ind = 0;
      while (ind < ln.size() && ln[ind] == ' ') ++ind;
      if (ind <= parent_indent && ind < ln.size()) break;
      const std::string part = trim(std::string_view(ln).substr(ind));
      if (q == '"') {
        size_t bs = 0;
        while (bs < combined.size() && combined[combined.size() - 1 - bs] == '\\') ++bs;
        if (bs % 2 == 1) {
          combined.pop_back();
          combined += part;
          prev_was_blank = false;
          ++idx;
          continue;
        }
      }
      if (part.empty()) {
        combined += (q == '"') ? "\\n" : "\n";
        prev_was_blank = true;
      } else {
        if (!combined.empty() && !prev_was_blank) combined.push_back(' ');
        combined += part;
        prev_was_blank = false;
      }
      ++idx;
    }
    return unquoteYamlScalar(combined);
  }

  // 3) 无引号普通标量
  std::string combined = stripUnquotedTrailingComment(first_trimmed, out_was_quoted);
  while (idx < lines.size()) {
    const std::string& ln = lines[idx];
    size_t ind = 0;
    while (ind < ln.size() && ln[ind] == ' ') ++ind;
    std::string_view rest = std::string_view(ln).substr(ind);
    if (rest.empty()) break;
    if (rest.front() == '#') {
      ++idx;
      continue;
    }
    if (ind <= parent_indent) break;
    if (rest.starts_with("- ") || rest == "-") break;
    bool dummy_q = false;
    const std::string cont = stripUnquotedTrailingComment(rest, dummy_q);
    if (!cont.empty()) {
      if (!combined.empty()) combined.push_back(' ');
      combined += cont;
    }
    ++idx;
  }
  return combined;
}

std::optional<nlohmann::json> parseGrantJsonRecordFromText(std::string_view text,
                                                           std::string_view key) {
  if (key.empty() || text.empty()) return std::nullopt;
  const auto lines = splitDocumentLines(text);
  bool in_records = false;
  size_t rec_indent = 0;
  size_t field_indent = 0;
  bool in_target = false;
  std::string target_kind;
  std::optional<nlohmann::json> payload;

  for (size_t i = 0; i < lines.size(); ++i) {
    const std::string& line = lines[i];
    size_t indent = 0;
    while (indent < line.size() && line[indent] == ' ') ++indent;
    std::string_view t = std::string_view(line).substr(indent);
    if (t.empty() || t.front() == '#') continue;

    if (indent == 0) {
      if (in_target) break;
      in_records = isTopLevelSectionHeader(t, "records");
      rec_indent = 0;
      continue;
    }
    if (!in_records) continue;

    if (rec_indent == 0) rec_indent = indent;
    if (indent == rec_indent) {
      if (in_target) break;
      if (auto kv = splitYamlKeyValue(t); kv.has_value() && kv->first == key) {
        in_target = true;
        field_indent = 0;
      }
      continue;
    }

    if (!in_target) continue;
    if (field_indent == 0) field_indent = indent;
    if (indent == field_indent) {
      auto kv = splitYamlKeyValue(t);
      if (!kv.has_value()) continue;
      if (kv->first == "kind") {
        target_kind = std::move(kv->second);
      } else if (kv->first == "payload") {
        const size_t colon = t.find(':');
        const std::string_view tail = (colon != std::string_view::npos) ? t.substr(colon + 1) : std::string_view{};
        size_t sub_idx = i + 1;
        bool p_quoted = false;
        const std::string scalar_val = consumeYamlScalarWithContinuations(lines, sub_idx, field_indent, tail, p_quoted);
        if (!scalar_val.empty() || p_quoted) {
          payload = parseYamlScalarValue(scalar_val, p_quoted);
        } else {
          payload = parseYamlBlockToJson(lines, sub_idx, field_indent + 1);
        }
        i = (sub_idx > 0) ? (sub_idx - 1) : i;
      }
    }
  }

  if (!in_target || target_kind != "grant" || !payload.has_value()) {
    return std::nullopt;
  }
  return payload;
}

// 从 .credentials.yaml 文本中解析 records.<key>（kind: api-key）的字段
std::optional<ApiKeyRecordFields> parseApiKeyRecordFields(std::string_view text, std::string_view key) {
  if (key.empty() || text.empty()) return std::nullopt;
  const auto lines = splitDocumentLines(text);
  bool in_records = false;
  size_t rec_indent = 0;
  bool in_target = false;
  bool is_api_key = false;
  size_t field_indent = 0;
  std::optional<std::string> secret;
  std::vector<std::pair<std::string, std::string>> env;
  for (size_t i = 0; i < lines.size(); ++i) {
    const std::string& line = lines[i];
    size_t indent = 0;
    while (indent < line.size() && line[indent] == ' ') ++indent;
    std::string_view t = std::string_view(line).substr(indent);
    if (t.empty() || t.front() == '#') continue;
    if (indent == 0) {
      if (in_target) break;
      in_records = isTopLevelSectionHeader(t, "records");
      rec_indent = 0;
      continue;
    }
    if (!in_records) continue;
    if (rec_indent == 0) rec_indent = indent;
    if (indent == rec_indent) {
      if (in_target) break;
      if (auto kv = splitYamlKeyValue(t); kv.has_value() && kv->first == key) {
        in_target = true;
        field_indent = 0;
      }
      continue;
    }
    if (!in_target) continue;
    if (field_indent == 0) field_indent = indent;
    if (indent != field_indent) continue;  // 只认记录自身的字段，别被嵌套块（如 grant payload）里的同名键骗到
    auto kv = splitYamlKeyValue(t);
    if (!kv.has_value()) continue;
    if (kv->first == "kind") is_api_key = (kv->second == "api-key");
    else if (kv->first == "key") secret = kv->second;  // splitYamlKeyValue 已解引号
    else if (kv->first == "env") {
      const size_t colon = t.find(':');
      const std::string_view tail = (colon != std::string_view::npos) ? t.substr(colon + 1) : std::string_view{};
      size_t sub_idx = i + 1;
      bool quoted = false;
      const std::string scalar_val = consumeYamlScalarWithContinuations(lines, sub_idx, field_indent, tail, quoted);
      if (scalar_val.empty() && !quoted) {
        const nlohmann::json ev = parseYamlBlockToJson(lines, sub_idx, field_indent + 1);
        if (ev.is_object()) {
          for (auto it = ev.begin(); it != ev.end(); ++it) {
            if (it.value().is_string()) env.emplace_back(it.key(), it.value().get<std::string>());
          }
        }
      }
      i = (sub_idx > 0) ? (sub_idx - 1) : i;
    }
  }
  if (!in_target || !is_api_key) return std::nullopt;
  ApiKeyRecordFields out;
  out.key = secret;
  out.env = std::move(env);
  return out;
}

std::optional<std::string> parseApiKeyRecordFromText(std::string_view text, std::string_view key) {
  auto fields = parseApiKeyRecordFields(text, key);
  if (!fields.has_value()) return std::nullopt;
  return fields->key;
}

namespace {
// records.<key> 原位替换的通用实现：has_new=false 即删除该记录；make_block(indent) 生成新块
std::string patchRecordsGeneric(std::optional<std::string> existing,
                                std::string_view key,
                                bool has_new,
                                const std::function<std::vector<std::string>(size_t)>& make_block,
                                bool* out_modified) {
  if (out_modified != nullptr) *out_modified = false;
  if (!existing.has_value()) {
    if (!has_new) return {};
    if (out_modified != nullptr) *out_modified = true;
    std::string out = "version: 1\nrecords:\n";
    for (const auto& l : make_block(2)) {
      out.append(l).push_back('\n');
    }
    return out;
  }

  auto lines = splitDocumentLines(*existing);
  bool has_version = false;
  for (const auto& l : lines) {
    if (l.starts_with("version:")) {
      has_version = true;
      break;
    }
  }
  if (!has_version && has_new) {
    lines.insert(lines.begin(), "version: 1");
  }

  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + 8);
  bool in_records = false;
  bool found_records = false;
  bool handled_key = false;
  bool records_has_entries = false;
  size_t records_header_out_idx = std::string::npos;
  size_t rec_indent = 0;
  bool skipping_target = false;

  auto appendNewBlock = [&]() {
    if (has_new && !handled_key) {
      for (const auto& bl : make_block(rec_indent > 0 ? rec_indent : 2)) {
        out_lines.push_back(bl);
      }
      handled_key = true;
      records_has_entries = true;
    }
  };

  std::vector<std::string> pending_trivia;
  auto flushPendingTrivia = [&]() {
    for (auto& tl : pending_trivia) out_lines.push_back(std::move(tl));
    pending_trivia.clear();
  };

  for (size_t i = 0; i < lines.size(); ++i) {
    const std::string& line = lines[i];
    size_t indent = 0;
    while (indent < line.size() && line[indent] == ' ') ++indent;
    std::string_view t = std::string_view(line).substr(indent);

    if (t.empty() || t.front() == '#') {
      if (skipping_target) {
        if (!t.empty() && t.front() == '#' && indent > rec_indent) {
          pending_trivia.clear();
          continue;
        }
        pending_trivia.push_back(line);
      } else {
        out_lines.push_back(line);
      }
      continue;
    }

    if (indent == 0) {
      if (in_records) {
        if (skipping_target) {
          skipping_target = false;
          flushPendingTrivia();
        }
        appendNewBlock();
        in_records = false;
      }
      if (isTopLevelSectionHeader(t, "records")) {
        found_records = true;
        in_records = true;
        rec_indent = 0;
        records_header_out_idx = out_lines.size();
        out_lines.push_back("records:");
        continue;
      }
      out_lines.push_back(line);
      continue;
    }

    if (in_records) {
      if (rec_indent == 0) rec_indent = indent;
      if (indent == rec_indent) {
        if (skipping_target) {
          skipping_target = false;
          flushPendingTrivia();
        }
        auto kv = splitYamlKeyValue(t);
        const std::string cur_key = kv.has_value() ? kv->first : std::string{};
        if (cur_key == key) {
          skipping_target = true;
          appendNewBlock();
          handled_key = true;
          continue;
        }
        records_has_entries = true;
      } else if (skipping_target && indent > rec_indent) {
        pending_trivia.clear();
        continue;
      }
    }
    out_lines.push_back(line);
  }
  if (skipping_target) flushPendingTrivia();

  if (in_records) {
    appendNewBlock();
  } else if (!found_records && has_new) {
    out_lines.push_back("records:");
    appendNewBlock();
  }

  if (out_modified != nullptr) {
    *out_modified = has_new || handled_key;
  }
  if (found_records && !records_has_entries && records_header_out_idx < out_lines.size()) {
    out_lines.erase(out_lines.begin() + static_cast<std::ptrdiff_t>(records_header_out_idx));
  }

  std::string out;
  for (const auto& l : out_lines) {
    out.append(l).push_back('\n');
  }
  return out;
}
}  // namespace

std::string patchRecordsSection(std::optional<std::string> existing,
                                std::string_view key,
                                const nlohmann::json* next_payload,
                                bool* out_modified) {
  return patchRecordsGeneric(std::move(existing), key, next_payload != nullptr,
                             [&](size_t ind) { return renderGrantJsonBlock(key, *next_payload, ind); },
                             out_modified);
}

std::string patchApiKeyRecordEx(std::optional<std::string> existing,
                                std::string_view key,
                                std::optional<std::string_view> secret,
                                const std::vector<std::pair<std::string, std::string>>& env,
                                bool* out_modified) {
  const bool has_new = secret.has_value();
  return patchRecordsGeneric(std::move(existing), key, has_new,
                             [&](size_t ind) { return renderApiKeyRecordBlockEx(key, *secret, env, ind); },
                             out_modified);
}

std::string patchApiKeyRecord(std::optional<std::string> existing,
                              std::string_view key,
                              std::optional<std::string_view> secret,
                              bool* out_modified) {
  return patchApiKeyRecordEx(std::move(existing), key, secret, {}, out_modified);
}

std::string patchApiKeyRecordFull(std::optional<std::string> existing,
                                  std::string_view key,
                                  bool present,
                                  std::optional<std::string_view> secret,
                                  const std::vector<std::pair<std::string, std::string>>& env,
                                  bool* out_modified) {
  std::optional<std::string> secret_str;
  if (secret.has_value()) secret_str = std::string(*secret);
  return patchRecordsGeneric(std::move(existing), key, present,
                             [&](size_t ind) {
                               return renderApiKeyRecordBlockFull(key, secret_str, env, ind);
                             },
                             out_modified);
}

}  // namespace dsh::compat::cred_yaml
