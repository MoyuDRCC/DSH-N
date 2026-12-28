#include "compat/session_store.h"

#include "base/log.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <set>

namespace dsh::compat {

namespace {

int hexDigitVal(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

int parseHex4(std::string_view s, size_t pos) noexcept {
  if (pos + 4 > s.size()) return -1;
  const int d0 = hexDigitVal(s[pos]);
  const int d1 = hexDigitVal(s[pos + 1]);
  const int d2 = hexDigitVal(s[pos + 2]);
  const int d3 = hexDigitVal(s[pos + 3]);
  if (d0 < 0 || d1 < 0 || d2 < 0 || d3 < 0) return -1;
  return (d0 << 12) | (d1 << 8) | (d2 << 4) | d3;
}

// 兼容 Node.js V8 JSON.stringify 产生的孤立 UTF-16 代理对转义（如 .slice() 截断 emoji 留下的 \udab9）及非法 UTF-8 字节
std::string sanitizeJsonLineForFallback(std::string_view src) {
  std::string out;
  out.reserve(src.size() + 16);
  bool in_str = false;

  for (size_t i = 0; i < src.size();) {
    const unsigned char b0 = static_cast<unsigned char>(src[i]);
    if (b0 == '"' && in_str) {
      in_str = false;
      out.push_back('"');
      ++i;
      continue;
    }
    if (b0 == '"' && !in_str) {
      in_str = true;
      out.push_back('"');
      ++i;
      continue;
    }
    if (in_str && b0 == '\\' && i + 1 < src.size()) {
      const char esc = src[i + 1];
      if (esc != 'u') {
        out.push_back('\\');
        out.push_back(esc);
        i += 2;
        continue;
      }
      const int u1 = parseHex4(src, i + 2);
      if (u1 >= 0xD800 && u1 <= 0xDBFF) {
        if (i + 12 <= src.size() && src[i + 6] == '\\' && src[i + 7] == 'u') {
          const int u2 = parseHex4(src, i + 8);
          if (u2 >= 0xDC00 && u2 <= 0xDFFF) {
            out.append(src.data() + i, 12);
            i += 12;
            continue;
          }
        }
        out.append("\\ufffd");
        i += 6;
        continue;
      }
      if (u1 >= 0xDC00 && u1 <= 0xDFFF) {
        out.append("\\ufffd");
        i += 6;
        continue;
      }
      out.push_back('\\');
      out.push_back('u');
      i += 2;
      continue;
    }

    if (b0 < 0x80u) {
      out.push_back(static_cast<char>(b0));
      ++i;
    } else if ((b0 & 0xE0u) == 0xC0u && i + 1 < src.size()) {
      const unsigned char b1 = static_cast<unsigned char>(src[i + 1]);
      if (b0 >= 0xC2u && (b1 & 0xC0u) == 0x80u) {
        out.append(src.data() + i, 2);
        i += 2;
      } else {
        out.append("\xEF\xBF\xBD");
        ++i;
      }
    } else if ((b0 & 0xF0u) == 0xE0u && i + 2 < src.size()) {
      const unsigned char b1 = static_cast<unsigned char>(src[i + 1]);
      const unsigned char b2 = static_cast<unsigned char>(src[i + 2]);
      const uint32_t cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
      if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && cp >= 0x800u && (cp < 0xD800u || cp > 0xDFFFu)) {
        out.append(src.data() + i, 3);
        i += 3;
      } else {
        out.append("\xEF\xBF\xBD");
        ++i;
      }
    } else if ((b0 & 0xF8u) == 0xF0u && i + 3 < src.size()) {
      const unsigned char b1 = static_cast<unsigned char>(src[i + 1]);
      const unsigned char b2 = static_cast<unsigned char>(src[i + 2]);
      const unsigned char b3 = static_cast<unsigned char>(src[i + 3]);
      const uint32_t cp = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) | ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
      if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u &&
          cp >= 0x10000u && cp <= 0x10FFFFu) {
        out.append(src.data() + i, 4);
        i += 4;
      } else {
        out.append("\xEF\xBF\xBD");
        ++i;
      }
    } else {
      out.append("\xEF\xBF\xBD");
      ++i;
    }
  }
  return out;
}

// ---- 零分配 JSON 词法扫描原语（用于跳过重型历史事件 DOM 构造） ----

void skipJsonWs(std::string_view s, size_t& pos) noexcept {
  while (pos < s.size()) {
    const unsigned char c = static_cast<unsigned char>(s[pos]);
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos;
    else break;
  }
}

// 利用 CRT memchr（内部 SIMD）快速跳过 JSON 字符串字面量，大幅加速大段 thinking/tool_result 扫描
bool skipJsonString(std::string_view s, size_t& pos, std::string_view* raw_inner = nullptr) noexcept {
  const size_t n = s.size();
  if (pos >= n || s[pos] != '"') return false;
  const size_t inner_start = ++pos;
  const char* base = s.data();
  while (pos < n) {
    const void* q = std::memchr(base + pos, '"', n - pos);
    if (!q) return false;
    const size_t qpos = static_cast<size_t>(static_cast<const char*>(q) - base);
    // 统计引号前连续反斜杠数量：偶数个表示未转义的真正闭合引号
    size_t bs = 0;
    size_t k = qpos;
    while (k > inner_start && base[k - 1] == '\\') {
      ++bs;
      --k;
    }
    if ((bs & 1u) == 0u) {
      if (raw_inner) *raw_inner = s.substr(inner_start, qpos - inner_start);
      pos = qpos + 1;
      return true;
    }
    pos = qpos + 1;
  }
  return false;
}

bool skipJsonValue(std::string_view s, size_t& pos, std::string_view* raw_val = nullptr) noexcept {
  skipJsonWs(s, pos);
  const size_t n = s.size();
  if (pos >= n) return false;
  const size_t start = pos;
  const char c = s[pos];
  if (c == '"') {
    if (!skipJsonString(s, pos)) return false;
    if (raw_val) *raw_val = s.substr(start, pos - start);
    return true;
  }
  if (c == '{' || c == '[') {
    int depth = 0;
    while (pos < n) {
      const char ch = s[pos];
      if (ch == '"') {
        if (!skipJsonString(s, pos)) return false;
        continue;
      }
      if (ch == '{' || ch == '[') {
        ++depth;
      } else if (ch == '}' || ch == ']') {
        --depth;
        if (depth == 0) {
          ++pos;
          if (raw_val) *raw_val = s.substr(start, pos - start);
          return true;
        }
      }
      ++pos;
    }
    return false;
  }
  while (pos < n) {
    const char ch = s[pos];
    if (ch == ',' || ch == '}' || ch == ']' || ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') break;
    ++pos;
  }
  if (pos == start) return false;
  if (raw_val) *raw_val = s.substr(start, pos - start);
  return true;
}

bool parseJsonU64(std::string_view tok, uint64_t& out) noexcept {
  if (tok.empty()) return false;
  uint64_t v = 0;
  const auto res = std::from_chars(tok.data(), tok.data() + tok.size(), v);
  if (res.ec == std::errc{} && res.ptr == tok.data() + tok.size()) {
    out = v;
    return true;
  }
  return false;
}

bool parseJsonI64(std::string_view tok, int64_t& out) noexcept {
  if (tok.empty()) return false;
  int64_t v = 0;
  const auto res = std::from_chars(tok.data(), tok.data() + tok.size(), v);
  if (res.ec == std::errc{} && res.ptr == tok.data() + tok.size()) {
    out = v;
    return true;
  }
  // 兼容浮点数时间戳（如 1700000000000.0 或科学计数法）
  char buf[64];
  if (tok.size() < sizeof(buf)) {
    std::memcpy(buf, tok.data(), tok.size());
    buf[tok.size()] = '\0';
    char* endp = nullptr;
    const double d = std::strtod(buf, &endp);
    if (endp == buf + tok.size() && std::isfinite(d)) {
      out = static_cast<int64_t>(d);
      return true;
    }
  }
  return false;
}

template <typename Fn>
bool forEachJsonObjectMember(std::string_view obj, Fn&& fn) {
  size_t pos = 0;
  skipJsonWs(obj, pos);
  if (pos >= obj.size() || obj[pos] != '{') return false;
  ++pos;
  skipJsonWs(obj, pos);
  if (pos < obj.size() && obj[pos] == '}') return true;
  while (pos < obj.size()) {
    skipJsonWs(obj, pos);
    std::string_view key;
    if (!skipJsonString(obj, pos, &key)) return false;
    skipJsonWs(obj, pos);
    if (pos >= obj.size() || obj[pos] != ':') return false;
    ++pos;
    std::string_view val;
    if (!skipJsonValue(obj, pos, &val)) return false;
    if (!fn(key, val)) return true;
    skipJsonWs(obj, pos);
    if (pos >= obj.size()) return false;
    if (obj[pos] == ',') {
      ++pos;
      continue;
    }
    if (obj[pos] == '}') return true;
    return false;
  }
  return false;
}

template <typename Fn>
bool forEachJsonArrayElement(std::string_view arr, Fn&& fn) {
  size_t pos = 0;
  skipJsonWs(arr, pos);
  if (pos >= arr.size() || arr[pos] != '[') return false;
  ++pos;
  skipJsonWs(arr, pos);
  if (pos < arr.size() && arr[pos] == ']') return true;
  while (pos < arr.size()) {
    std::string_view elem;
    if (!skipJsonValue(arr, pos, &elem)) return false;
    if (!fn(elem)) return true;
    skipJsonWs(arr, pos);
    if (pos >= arr.size()) return false;
    if (arr[pos] == ',') {
      ++pos;
      continue;
    }
    if (arr[pos] == ']') return true;
    return false;
  }
  return false;
}

std::string decodeJsonStringSlice(std::string_view quoted) {
  if (quoted.size() < 2 || quoted.front() != '"' || quoted.back() != '"') return {};
  const std::string_view inner = quoted.substr(1, quoted.size() - 2);
  if (inner.find('\\') == std::string_view::npos) {
    return std::string(inner);
  }
  try {
    auto j = nlohmann::json::parse(quoted);
    if (j.is_string()) return j.get<std::string>();
  } catch (...) {
    try {
      auto j = nlohmann::json::parse(sanitizeJsonLineForFallback(quoted));
      if (j.is_string()) return j.get<std::string>();
    } catch (...) {
    }
  }
  return {};
}

bool isCoreEventKey(std::string_view key) noexcept {
  return key == "type" || key == "seq" || key == "time" || key == "data" ||
         key == "ignorable" || key == "surfaceOp" || key == "sourceEventSeqs";
}

bool isNonEmptyJsonString(std::string_view val) noexcept {
  return val.size() > 2 && val.front() == '"' && val.back() == '"';
}

// 从紧凑流块（text-chunks / reasoning-chunks / tool-call-chunks）零分配提取首个非空分片时刻
int64_t extractCompactRunFirstTokenMs(std::string_view rtype,
                                      int64_t time0,
                                      std::string_view name_val,
                                      std::string_view frags_arr,
                                      std::string_view dt_arr) noexcept {
  if (time0 <= 0) return -1;
  if (rtype == "tool-call-chunks" && isNonEmptyJsonString(name_val)) {
    return time0;
  }
  if (frags_arr.empty() || frags_arr.front() != '[') return -1;

  size_t dt_pos = 0;
  bool dt_ok = (!dt_arr.empty() && dt_arr.front() == '[');
  if (dt_ok) {
    dt_pos = 1;
    skipJsonWs(dt_arr, dt_pos);
    if (dt_pos >= dt_arr.size() || dt_arr[dt_pos] == ']') dt_ok = false;
  }

  int64_t cur_t = time0;
  size_t idx = 0;
  int64_t found_t = -1;
  forEachJsonArrayElement(frags_arr, [&](std::string_view frag) -> bool {
    if (idx > 0 && dt_ok) {
      std::string_view dt_tok;
      if (skipJsonValue(dt_arr, dt_pos, &dt_tok)) {
        int64_t delta = 0;
        if (parseJsonI64(dt_tok, delta)) cur_t += delta;
        skipJsonWs(dt_arr, dt_pos);
        if (dt_pos < dt_arr.size() && dt_arr[dt_pos] == ',') {
          ++dt_pos;
          skipJsonWs(dt_arr, dt_pos);
        } else {
          dt_ok = false;
        }
      } else {
        dt_ok = false;
      }
    }
    ++idx;
    if (isNonEmptyJsonString(frag)) {
      found_t = cur_t;
      return false;
    }
    return true;
  });
  return found_t;
}

bool extractUsageFromSlice(std::string_view usage_slice, AssistantLightSummary& out) {
  if (usage_slice.empty() || usage_slice.front() != '{') return false;
  try {
    auto u = nlohmann::json::parse(usage_slice);
    if (!u.is_object()) return false;
    out.has_usage = true;
    out.input_tokens = std::max<int64_t>(0, u.value("inputTokens", int64_t{0}));
    out.output_tokens = std::max<int64_t>(0, u.value("outputTokens", int64_t{0}));
    out.cache_read_tokens = std::max<int64_t>(0, u.value("cacheReadTokens", int64_t{0}));
    out.cache_write_tokens = std::max<int64_t>(0, u.value("cacheWriteTokens", int64_t{0}));
    out.reasoning_tokens = std::max<int64_t>(0, u.value("reasoningTokens", int64_t{0}));
    return true;
  } catch (...) {
    return false;
  }
}

}  // namespace

bool SessionStore::scanEventEnvelope(std::string_view line, SessionEventEnvelope& out) noexcept {
  while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
    line.remove_suffix(1);
  }
  out = SessionEventEnvelope{};
  bool ok = forEachJsonObjectMember(line, [&](std::string_view key, std::string_view val) -> bool {
    if (key == "type" && val.size() >= 2 && val.front() == '"' && val.back() == '"') {
      out.type = val.substr(1, val.size() - 2);
    } else if (key == "seq") {
      uint64_t v = 0;
      if (parseJsonU64(val, v)) {
        out.seq = v;
        out.has_seq = true;
      }
    } else if (key == "time") {
      int64_t t = 0;
      if (parseJsonI64(val, t)) out.time_ms = t;
    } else if (key == "ignorable") {
      out.ignorable = (val == "true");
    } else if (key == "data") {
      out.data_raw = val;
    } else if (key == "surfaceOp") {
      out.has_surface_op = true;
      if (val == "\"append\"") {
        out.surface_is_append = true;
      } else if (!val.empty() && val.front() == '{') {
        bool is_rep = false;
        uint64_t sseq = 0;
        uint64_t eseq = 0;
        forEachJsonObjectMember(val, [&](std::string_view sk, std::string_view sv) -> bool {
          if (sk == "op" && sv == "\"replace\"") is_rep = true;
          else if (sk == "startSeq") (void)parseJsonU64(sv, sseq);
          else if (sk == "endSeq") (void)parseJsonU64(sv, eseq);
          return true;
        });
        if (is_rep) {
          out.surface_is_replace = true;
          out.replace_start_seq = sseq;
          out.replace_end_seq = eseq;
        }
      }
    }
    return true;
  });
  if (!ok || out.type.empty()) return false;

  // 对轮/步控制事件顺带零分配窥探 data 顶层的 turn / step 整数（assistant/message 由专用摘要扫描一次性提取）
  if (!out.data_raw.empty() && out.data_raw.front() == '{' &&
      (out.type == "turn/start" || out.type == "turn/end" ||
       out.type == "step/start" || out.type == "step/end" ||
       out.type == "llm/retry-started")) {
    forEachJsonObjectMember(out.data_raw, [&](std::string_view dk, std::string_view dv) -> bool {
      if (dk == "turn") {
        int64_t v = 0;
        if (parseJsonI64(dv, v)) {
          out.data_turn = static_cast<int>(v);
          out.has_data_turn = true;
        }
      } else if (dk == "step") {
        int64_t v = 0;
        if (parseJsonI64(dv, v)) {
          out.data_step = static_cast<int>(v);
          out.has_data_step = true;
        }
      }
      return !(out.has_data_turn && out.has_data_step);
    });
  }
  return true;
}

void SessionStore::extractAssistantLightSummary(std::string_view data_raw, AssistantLightSummary& out) {
  out = AssistantLightSummary{};
  if (data_raw.empty() || data_raw.front() != '{') return;

  std::string_view stream_slice;
  forEachJsonObjectMember(data_raw, [&](std::string_view key, std::string_view val) -> bool {
    if (key == "turn") {
      int64_t v = 0;
      if (parseJsonI64(val, v)) {
        out.has_turn = true;
        out.turn = static_cast<int>(v);
      }
    } else if (key == "step") {
      int64_t v = 0;
      if (parseJsonI64(val, v)) {
        out.has_step = true;
        out.step = static_cast<int>(v);
      }
    } else if (key == "firstTokenMs") {
      int64_t v = 0;
      if (parseJsonI64(val, v)) out.first_token_ms = v;
    } else if (key == "usage") {
      (void)extractUsageFromSlice(val, out);
    } else if (key == "stream") {
      stream_slice = val;
    } else if (key == "message" && !val.empty() && val.front() == '{') {
      forEachJsonObjectMember(val, [&](std::string_view mk, std::string_view mv) -> bool {
        if (mk == "id" && mv.size() >= 2 && mv.front() == '"') {
          out.msg_id = decodeJsonStringSlice(mv);
        } else if (mk == "content" && !mv.empty() && mv.front() == '[') {
          forEachJsonArrayElement(mv, [&](std::string_view blk) -> bool {
            if (blk.empty() || blk.front() != '{') return true;
            std::string_view btype;
            std::string_view text_val;
            std::string_view tool_name;
            std::string_view tool_input;
            forEachJsonObjectMember(blk, [&](std::string_view bk, std::string_view bv) -> bool {
              if (bk == "type" && bv.size() >= 2 && bv.front() == '"') {
                btype = bv.substr(1, bv.size() - 2);
              } else if (bk == "text") {
                text_val = bv;
              } else if (bk == "name" && bv.size() >= 2 && bv.front() == '"') {
                tool_name = bv.substr(1, bv.size() - 2);
              } else if (bk == "input" || bk == "arguments") {
                tool_input = bv;
              }
              return true;
            });
            if (btype == "text" && !text_val.empty()) {
              std::string decoded = decodeJsonStringSlice(text_val);
              if (!decoded.empty()) out.last_text_utf8 = std::move(decoded);
            } else if ((btype == "tool_use" || btype == "tool_call" || btype == "tool-call") &&
                       (tool_name == "todo_write" || tool_name == "update_todos") &&
                       !tool_input.empty()) {
              if (tool_input.front() == '"') {
                out.todo_tool_args_json.push_back(decodeJsonStringSlice(tool_input));
              } else {
                out.todo_tool_args_json.emplace_back(tool_input);
              }
            }
            return true;
          });
        }
        return true;
      });
    }
    return true;
  });

  // 若顶层无 usage 或 firstTokenMs，按需扫描 stream 数组提取最后一条 usage 与首 token 时刻（兼容紧凑块与散装 chunk）
  const bool need_stream_usage = !out.has_usage;
  if ((need_stream_usage || out.first_token_ms <= 0) && !stream_slice.empty() && stream_slice.front() == '[') {
    forEachJsonArrayElement(stream_slice, [&](std::string_view elem) -> bool {
      if (elem.empty() || elem.front() != '{') return true;
      std::string_view rtype;
      std::string_view chunk_val;
      std::string_view rname;
      std::string_view rtexts;
      std::string_view rargs;
      std::string_view rdt;
      int64_t rtime = -1;
      int64_t rtime0 = -1;
      forEachJsonObjectMember(elem, [&](std::string_view rk, std::string_view rv) -> bool {
        if (rk == "type" && rv.size() >= 2 && rv.front() == '"') rtype = rv.substr(1, rv.size() - 2);
        else if (rk == "chunk") chunk_val = rv;
        else if (rk == "time" || rk == "timestamp") (void)parseJsonI64(rv, rtime);
        else if (rk == "time0") (void)parseJsonI64(rv, rtime0);
        else if (rk == "name") rname = rv;
        else if (rk == "texts") rtexts = rv;
        else if (rk == "args") rargs = rv;
        else if (rk == "dt") rdt = rv;
        return true;
      });
      if (rtype == "chunk" && !chunk_val.empty() && chunk_val.front() == '{') {
        std::string_view ctype;
        std::string_view uval;
        std::string_view text_val;
        std::string_view name_val;
        std::string_view args_val;
        std::string_view args2_val;
        forEachJsonObjectMember(chunk_val, [&](std::string_view ck, std::string_view cv) -> bool {
          if (ck == "type" && cv.size() >= 2 && cv.front() == '"') ctype = cv.substr(1, cv.size() - 2);
          else if (ck == "usage") uval = cv;
          else if (ck == "text") text_val = cv;
          else if (ck == "name") name_val = cv;
          else if (ck == "argumentsDelta") args_val = cv;
          else if (ck == "argsDelta") args2_val = cv;
          return true;
        });
        if (need_stream_usage && ctype == "usage" && !uval.empty()) {
          (void)extractUsageFromSlice(uval, out);
        } else if (out.first_token_ms <= 0 && rtime > 0) {
          bool ok = false;
          if (ctype == "text-delta" || ctype == "reasoning-delta") {
            ok = isNonEmptyJsonString(text_val);
          } else if (ctype == "tool-call-delta") {
            ok = isNonEmptyJsonString(name_val) || isNonEmptyJsonString(args_val) || isNonEmptyJsonString(args2_val);
          }
          if (ok) out.first_token_ms = rtime;
        }
      } else if (out.first_token_ms <= 0 && rtime0 > 0 &&
                 (rtype == "text-chunks" || rtype == "reasoning-chunks" || rtype == "tool-call-chunks")) {
        const std::string_view frags = (rtype == "tool-call-chunks") ? rargs : rtexts;
        const int64_t ft = extractCompactRunFirstTokenMs(rtype, rtime0, rname, frags, rdt);
        if (ft > 0) out.first_token_ms = ft;
      }
      // 顶层已有 usage 且首 token 已命中时立即早退，避免无谓扫完巨型流数组
      return need_stream_usage || out.first_token_ms <= 0;
    });
  }
}

std::string_view SessionStore::peekJsonStringField(std::string_view obj_raw,
                                                   std::string_view key1,
                                                   std::string_view key2) noexcept {
  std::string_view found;
  std::string_view nested_msg;
  forEachJsonObjectMember(obj_raw, [&](std::string_view k, std::string_view v) -> bool {
    if ((k == key1 || (!key2.empty() && k == key2)) && v.size() >= 2 && v.front() == '"' && v.back() == '"') {
      found = v.substr(1, v.size() - 2);
      return false;
    }
    if (k == "message" && !v.empty() && v.front() == '{') {
      nested_msg = v;
    }
    return true;
  });
  if (!found.empty() || nested_msg.empty()) return found;
  forEachJsonObjectMember(nested_msg, [&](std::string_view k, std::string_view v) -> bool {
    if ((k == key1 || (!key2.empty() && k == key2)) && v.size() >= 2 && v.front() == '"' && v.back() == '"') {
      found = v.substr(1, v.size() - 2);
      return false;
    }
    return true;
  });
  return found;
}

size_t SessionStore::peekRequestHeaderToolsBytes(std::string_view data_raw) noexcept {
  size_t tools_bytes = 0;
  forEachJsonObjectMember(data_raw, [&](std::string_view k, std::string_view v) -> bool {
    if (k == "header" && !v.empty() && v.front() == '{') {
      forEachJsonObjectMember(v, [&](std::string_view hk, std::string_view hv) -> bool {
        if (hk == "tools" && !hv.empty() && hv.front() == '[') {
          tools_bytes = hv.size();
          return false;
        }
        return true;
      });
      return false;
    }
    return true;
  });
  return tools_bytes;
}

Result<SessionHeader> SessionStore::parseHeaderLine(std::string_view line) {
  while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
    line.remove_suffix(1);
  }
  if (line.empty()) {
    return Error::make(ErrorDomain::Format, "EMPTY_HEADER", "Empty session header line");
  }

  nlohmann::json j;
  try {
    j = nlohmann::json::parse(line);
  } catch (const std::exception&) {
    try {
      j = nlohmann::json::parse(sanitizeJsonLineForFallback(line));
    } catch (const std::exception& e) {
      return Error::make(ErrorDomain::Format, "CORRUPT_HEADER_JSON",
                         std::string("Header is not valid JSON: ") + e.what());
    }
  }
  if (!j.is_object()) {
    return Error::make(ErrorDomain::Format, "CORRUPT_HEADER", "Header record must be a JSON object");
  }

  if (j.contains("version") && j["version"].is_number_integer()) {
    const int ver = j["version"].get<int>();
    if (ver > kSessionFormatVersion || ver < 0) {
      return Error::make(ErrorDomain::Format, "SESSION_FORMAT_UNSUPPORTED",
                         "Session format version " + std::to_string(ver) +
                             " is not supported by this build (max v4); please upgrade DSH-N");
    }
  } else {
    return Error::make(ErrorDomain::Format, "CORRUPT_HEADER", "Missing numeric header version");
  }

  if (j.contains("sandboxMode") || j.contains("approvalPolicy")) {
    return Error::make(ErrorDomain::Format, "RETIRED_HEADER_FIELDS",
                       "Session header contains retired policy baseline fields");
  }

  if (!j.contains("type") || !j["type"].is_string() || j["type"].get<std::string>() != "session") {
    return Error::make(ErrorDomain::Format, "CORRUPT_HEADER", "Header type must be 'session'");
  }
  if (!j.contains("id") || !j["id"].is_string() || j["id"].get<std::string>().empty()) {
    return Error::make(ErrorDomain::Format, "CORRUPT_HEADER", "Header missing valid session id");
  }
  if (!j.contains("createdAt") || !j["createdAt"].is_number()) {
    return Error::make(ErrorDomain::Format, "CORRUPT_HEADER", "Header missing numeric createdAt");
  }

  SessionHeader h;
  h.version = j["version"].get<int>();
  h.id = j["id"].get<std::string>();
  h.created_at_ms = static_cast<int64_t>(j["createdAt"].get<double>());
  h.is_seeded = (j.contains("isSeeded") && j["isSeeded"].is_boolean()) ? j["isSeeded"].get<bool>() : false;
  h.delegation_depth = (j.contains("delegationDepth") && j["delegationDepth"].is_number_integer())
                           ? j["delegationDepth"].get<int>()
                           : 0;

  if (j.contains("cwd") && j["cwd"].is_string()) h.cwd = j["cwd"].get<std::string>();
  if (j.contains("parentSession") && j["parentSession"].is_string()) h.parent_session = j["parentSession"].get<std::string>();
  if (j.contains("origin") && j["origin"].is_string()) h.origin = j["origin"].get<std::string>();
  if (j.contains("agentPreset") && j["agentPreset"].is_string()) h.agent_preset = j["agentPreset"].get<std::string>();

  if (h.version == kSessionFormatVersion) {
    static const std::set<std::string> kAllowed = {
        "type", "version", "id", "createdAt", "isSeeded", "delegationDepth",
        "cwd", "parentSession", "origin", "agentPreset"};
    for (auto it = j.begin(); it != j.end(); ++it) {
      if (kAllowed.find(it.key()) == kAllowed.end()) {
        return Error::make(ErrorDomain::Format, "UNKNOWN_HEADER_FIELD",
                           "Unexpected field in v4 session header: " + it.key());
      }
    }
  }
  return h;
}

nlohmann::json SessionStore::serializeHeader(const SessionHeader& h) {
  nlohmann::json j = {
      {"type", "session"},
      {"version", kSessionFormatVersion},
      {"id", h.id},
      {"createdAt", h.created_at_ms},
      {"isSeeded", h.is_seeded},
      {"delegationDepth", h.delegation_depth},
  };
  if (h.cwd.has_value() && !h.cwd->empty()) j["cwd"] = *h.cwd;
  if (h.parent_session.has_value() && !h.parent_session->empty()) j["parentSession"] = *h.parent_session;
  if (h.origin.has_value() && !h.origin->empty()) j["origin"] = *h.origin;
  if (h.agent_preset.has_value() && !h.agent_preset->empty()) j["agentPreset"] = *h.agent_preset;
  return j;
}

Result<SessionEvent> SessionStore::parseEventLine(std::string_view line, int source_version) {
  while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
    line.remove_suffix(1);
  }
  // 零分配捕获原始 "data" 字节跨度，彻底消除后续投影期 ev.data.dump().size() 重序列化
  uint32_t raw_data_len = 0;
  forEachJsonObjectMember(line, [&](std::string_view k, std::string_view v) -> bool {
    if (k == "data") {
      raw_data_len = static_cast<uint32_t>(std::min<size_t>(v.size(), UINT32_MAX));
      return false;
    }
    return true;
  });

  nlohmann::json j;
  try {
    j = nlohmann::json::parse(line);
  } catch (const std::exception&) {
    try {
      j = nlohmann::json::parse(sanitizeJsonLineForFallback(line));
    } catch (const std::exception& e) {
      return Error::make(ErrorDomain::Format, "CORRUPT_EVENT_JSON",
                         std::string("Event line is not valid JSON: ") + e.what());
    }
  }
  if (!j.is_object()) {
    return Error::make(ErrorDomain::Format, "CORRUPT_EVENT", "Event line must be a JSON object");
  }
  auto type_it = j.find("type");
  if (type_it == j.end() || !type_it->is_string()) {
    return Error::make(ErrorDomain::Format, "CORRUPT_EVENT", "Event missing string type");
  }

  SessionEvent ev;
  ev.type = type_it->get<std::string>();
  ev.raw_data_bytes = raw_data_len;
  if (auto it = j.find("seq"); it != j.end() && it->is_number_unsigned()) {
    ev.seq = it->get<uint64_t>();
  }
  if (auto it = j.find("time"); it != j.end() && it->is_number()) {
    ev.time_ms = static_cast<int64_t>(it->get<double>());
  }
  if (auto it = j.find("ignorable"); it != j.end() && it->is_boolean()) {
    ev.ignorable = it->get<bool>();
  }
  if (auto it = j.find("data"); it != j.end()) {
    ev.data = std::move(*it);
  }

  if (auto it = j.find("surfaceOp"); it != j.end()) {
    const auto& sop = *it;
    if (sop.is_string() && sop.get_ref<const std::string&>() == "append") {
      ev.surface_op = true;
    } else if (sop.is_object() && sop.contains("op") && sop["op"].is_string() &&
               sop["op"].get_ref<const std::string&>() == "replace") {
      ev.surface_op = SurfaceReplace{
          (sop.contains("startSeq") && sop["startSeq"].is_number_unsigned()) ? sop["startSeq"].get<uint64_t>() : 0,
          (sop.contains("endSeq") && sop["endSeq"].is_number_unsigned()) ? sop["endSeq"].get<uint64_t>() : 0,
      };
    }
  } else if (source_version < kSessionFormatVersion && isSurfaceEventType(ev.type)) {
    ev.surface_op = true;
  }

  if (auto it = j.find("sourceEventSeqs"); it != j.end() && it->is_array()) {
    ev.source_event_seqs.reserve(it->size());
    for (const auto& item : *it) {
      if (item.is_number_unsigned() || item.is_number_integer()) {
        ev.source_event_seqs.push_back(item.get<uint64_t>());
      }
    }
  }

  if (source_version == kSessionFormatVersion &&
      !isKnownSessionEventType(ev.type) &&
      !isPluginRecordType(ev.type) &&
      !ev.ignorable) {
    return Error::make(ErrorDomain::Format, "UNKNOWN_REQUIRED_EVENT",
                       "Unrecognized non-ignorable session event type: " + ev.type);
  }

  if (ev.type == "environment/change" && !isValidEnvironmentChangeData(ev.data)) {
    return Error::make(ErrorDomain::Format, "INVALID_ENVIRONMENT_CHANGE_DATA",
                       "environment/change data must contain only a non-empty string id");
  }
  if (ev.type == "environment/change" && ev.ignorable) {
    return Error::make(ErrorDomain::Format, "ENVIRONMENT_CHANGE_IGNORABLE",
                       "environment/change must not be marked ignorable");
  }

  nlohmann::json extras = nlohmann::json::object();
  for (auto it = j.begin(); it != j.end(); ++it) {
    if (!isCoreEventKey(it.key())) {
      extras[it.key()] = std::move(it.value());
    }
  }
  if (!extras.empty()) {
    ev.extra_fields = std::move(extras);
  }
  return ev;
}

nlohmann::json SessionStore::serializeEvent(const SessionEvent& ev) {
  nlohmann::json j = {
      {"type", ev.type},
      {"seq", ev.seq},
      {"time", ev.time_ms},
      {"data", ev.data},
  };
  // 凡不在 66 项白名单内的扩展/插件事件一律强制标注 ignorable: true，保证 DSH 可安全跳过而不 Fail-Closed 拒读
  if (ev.type != "environment/change" && (ev.ignorable || !isUpstreamKnownSessionEventType(ev.type))) {
    j["ignorable"] = true;
  }
  if (const auto* is_append = std::get_if<bool>(&ev.surface_op); is_append != nullptr && *is_append) {
    j["surfaceOp"] = "append";
  } else if (const auto* rep = std::get_if<SurfaceReplace>(&ev.surface_op)) {
    j["surfaceOp"] = {
        {"op", "replace"},
        {"startSeq", rep->start_seq},
        {"endSeq", rep->end_seq},
    };
  }
  if (!ev.source_event_seqs.empty()) {
    j["sourceEventSeqs"] = ev.source_event_seqs;
  }
  if (ev.extra_fields.has_value() && ev.extra_fields->is_object()) {
    for (auto it = ev.extra_fields->begin(); it != ev.extra_fields->end(); ++it) {
      if (!j.contains(it.key())) {
        j[it.key()] = it.value();
      }
    }
  }
  return j;
}

std::vector<SessionEvent> SessionStore::buildForkSeed(const std::vector<SessionEvent>& source_events,
                                                      uint64_t inherited_count,
                                                      int64_t now_ms) {
  const size_t cut = std::min<size_t>(static_cast<size_t>(inherited_count), source_events.size());
  std::vector<SessionEvent> seed;
  seed.reserve(cut + 2);
  for (size_t i = 0; i < cut; ++i) {
    SessionEvent copy = source_events[i];
    copy.seq = static_cast<SessionSeq>(i);
    seed.push_back(std::move(copy));
  }
  SessionEvent marker;
  marker.type = "session/end-seed";
  marker.seq = static_cast<SessionSeq>(seed.size());
  // 与上游对齐：种子边界标记沿用截断边界事件的时间，空前缀才回退当前时间。
  marker.time_ms = cut > 0 ? source_events[cut - 1].time_ms : now_ms;
  marker.data = {{"inherited", true}};
  seed.push_back(std::move(marker));
  return seed;
}

bool SessionStore::packToolResultContent(SessionEvent& ev) {
  if (ev.type != "tool/result" || !ev.packed_tool_content.empty() || !ev.data.is_object()) return false;
  auto mit = ev.data.find("message");
  if (mit == ev.data.end() || !mit->is_object()) return false;
  auto cit = mit->find("content");
  if (cit == mit->end() || (!cit->is_array() && !cit->is_string())) return false;

  // 先 O(块数) 估算正文长度，未达 8 KiB 阈值直接跳过，避免对小输出产生 dump/压缩开销
  constexpr size_t kMinPackBytes = 8192u;
  size_t rough_bytes = 0;
  if (cit->is_string()) {
    rough_bytes = cit->get_ref<const std::string&>().size();
  } else {
    for (const auto& blk : *cit) {
      if (!blk.is_object()) continue;
      if (auto tit = blk.find("text"); tit != blk.end() && tit->is_string()) {
        rough_bytes += tit->get_ref<const std::string&>().size();
      } else if (auto dit = blk.find("data"); dit != blk.end() && dit->is_string()) {
        rough_bytes += dit->get_ref<const std::string&>().size();
      }
      if (rough_bytes >= kMinPackBytes) break;
    }
  }
  if (rough_bytes < kMinPackBytes) return false;

  const std::string raw = cit->dump();
  if (raw.size() < kMinPackBytes) return false;
  auto compressed = compressZstdFrame(raw, /*compression_level=*/1);
  if (!compressed) return false;
  // 仅在压缩收益达到 30% 以上时保留压缩态，低压缩率/随机载荷保持原文避免双重开销
  if (compressed.value().size() * 100u >= raw.size() * 70u) return false;

  ev.packed_tool_content = std::move(compressed.value());
  ev.packed_tool_content.shrink_to_fit();
  *cit = nlohmann::json::array();
  ev.raw_data_bytes = 0;
  return true;
}

nlohmann::json SessionStore::unpackToolResultContent(const SessionEvent& ev) {
  if (ev.packed_tool_content.empty()) return {};
  const auto bytes = std::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(ev.packed_tool_content.data()), ev.packed_tool_content.size());
  auto decoded = decompressFirstZstdFrame(bytes);
  if (!decoded) return {};
  try {
    return nlohmann::json::parse(decoded.value());
  } catch (...) {
    return {};
  }
}

bool SessionStore::restoreToolResultContentInPlace(SessionEvent& ev) {
  if (ev.packed_tool_content.empty()) return true;
  nlohmann::json restored = unpackToolResultContent(ev);
  if (restored.is_null() || !ev.data.is_object()) {
    DSH_LOG_ERROR("compat", "Failed to restore packed tool/result content at seq=" + std::to_string(ev.seq));
    return false;
  }
  auto mit = ev.data.find("message");
  if (mit == ev.data.end() || !mit->is_object()) {
    DSH_LOG_ERROR("compat", "Missing message object while restoring packed tool/result at seq=" + std::to_string(ev.seq));
    return false;
  }
  (*mit)["content"] = std::move(restored);
  ev.packed_tool_content.clear();
  ev.packed_tool_content.shrink_to_fit();
  return true;
}

}  // namespace dsh::compat
