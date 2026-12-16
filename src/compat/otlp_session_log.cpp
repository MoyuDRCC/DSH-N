#include "compat/otlp_session_log.h"

#include "base/crypto.h"
#include "compat/session_store.h"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <limits>
#include <string>
#include <unordered_set>
#include <vector>

namespace dsh::compat {

namespace {

constexpr std::string_view kRedacted = "[REDACTED]";
constexpr size_t kEmptyBodyBytes = 13;  // R"({"events":[]})"

inline bool isAlpha(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
inline bool isAlnum(char c) noexcept { return isAlpha(c) || (c >= '0' && c <= '9'); }
inline bool isUpperAlnum(char c) noexcept { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }
inline char toLower(char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }
// 判定前导词边界：仅排除紧邻标识符的字母数字与 _/-，其余标点与空白均视为边界
inline bool isLeadingBoundary(char prev) noexcept { return !isAlnum(prev) && prev != '_' && prev != '-'; }

bool startsWithIgnoreCase(std::string_view text, size_t pos, std::string_view prefix) noexcept {
  if (pos + prefix.size() > text.size()) return false;
  for (size_t i = 0; i < prefix.size(); ++i) {
    if (toLower(text[pos + i]) != toLower(prefix[i])) return false;
  }
  return true;
}

// 跳过协议标识键，避免误伤 UUID / sha256 / callId 等追踪字段
bool isProtocolIdKey(std::string_view key) {
  static const std::unordered_set<std::string_view> kIds = {
      "id", "callid", "call_id", "sessionid", "session_id", "attachmentid", "attachment_id",
      "sha256", "goalid", "goal_id", "compactionid", "compaction_id", "messageid", "message_id",
      "toolcallid", "tool_call_id", "batchid", "batch_id", "parentsession", "parent_session",
  };
  std::string low;
  low.reserve(key.size());
  for (char c : key) low.push_back(toLower(c));
  return kIds.contains(low);
}

// 按分隔符与驼峰拆分为小写词段，精确匹配敏感键名并排除 token 计数/时延指标键
bool isSensitiveKeyName(std::string_view raw_key) {
  std::vector<std::string> words;
  std::string cur;
  auto flush = [&]() {
    if (!cur.empty()) { words.push_back(std::move(cur)); cur.clear(); }
  };
  for (size_t i = 0; i < raw_key.size(); ++i) {
    const char c = raw_key[i];
    if (c == '_' || c == '-' || c == '.' || c == ' ') { flush(); continue; }
    if (c >= 'A' && c <= 'Z' && !cur.empty()) {
      const char prev = raw_key[i - 1];
      const bool after_lower_or_digit = (prev >= 'a' && prev <= 'z') || (prev >= '0' && prev <= '9');
      const bool acronym_end = (prev >= 'A' && prev <= 'Z') && i + 1 < raw_key.size() &&
                               (raw_key[i + 1] >= 'a' && raw_key[i + 1] <= 'z');
      if (after_lower_or_digit || acronym_end) flush();
    }
    cur.push_back(toLower(c));
  }
  flush();
  if (words.empty()) return false;

  for (const auto& w : words) {
    if (w == "tokens" || w == "tokenizer") return false;
  }
  const std::string& last = words.back();
  if (words.size() >= 2 && last == "token") {
    const std::string& prev = words[words.size() - 2];
    if (prev == "input" || prev == "output" || prev == "total" || prev == "max" ||
        prev == "prompt" || prev == "completion" || prev == "cached" ||
        prev == "reasoning" || prev == "context" || prev == "first") {
      return false;
    }
  }
  for (const auto& w : words) {
    if (w == "password" || w == "passwd" || w == "secret" || w == "apikey" || w == "authorization") return true;
  }
  if (last == "cookie" || last == "token") return true;
  if (words.size() >= 2 && last == "key") {
    const std::string& prev = words[words.size() - 2];
    if (prev == "api" || prev == "private" || prev == "access" || prev == "signing") return true;
  }
  return false;
}

// 整块替换 PEM 私钥（-----BEGIN ... PRIVATE KEY----- 至 -----END ... PRIVATE KEY-----），无匹配时零拷贝返回
bool redactPemBlocksInPlace(std::string& text) {
  static constexpr std::string_view kBegin = "-----BEGIN ";
  static constexpr std::string_view kPriv = "PRIVATE KEY-----";
  static constexpr std::string_view kEnd = "-----END ";
  const std::string_view input(text);
  size_t pos = 0;
  std::string out;
  bool modified = false;
  while (pos < input.size()) {
    const size_t b = input.find(kBegin, pos);
    if (b == std::string_view::npos) {
      if (modified) out.append(input.substr(pos));
      break;
    }
    const size_t nl = input.find('\n', b);
    const size_t hdr_end = std::min(nl == std::string_view::npos ? input.size() : nl, b + 80);
    const size_t pk = input.substr(b, hdr_end - b).find(kPriv);
    if (pk == std::string_view::npos) {
      if (modified) out.append(input.substr(pos, (b + kBegin.size()) - pos));
      pos = b + kBegin.size();
      continue;
    }
    if (!modified) {
      out.reserve(input.size());
      out.append(input.substr(0, b));
      modified = true;
    } else {
      out.append(input.substr(pos, b - pos));
    }
    out.append(kRedacted);
    size_t search = b + pk + kPriv.size();
    size_t after = input.size();
    while (search < input.size()) {
      const size_t e = input.find(kEnd, search);
      if (e == std::string_view::npos) break;
      const size_t enl = input.find('\n', e);
      const size_t elim = std::min(enl == std::string_view::npos ? input.size() : enl, e + 80);
      const size_t epk = input.substr(e, elim - e).find(kPriv);
      if (epk != std::string_view::npos) { after = e + epk + kPriv.size(); break; }
      search = e + kEnd.size();
    }
    pos = after;
  }
  if (modified) text = std::move(out);
  return modified;
}

// 匹配已知前缀凭据与三段 JWT，命中返回结束偏移，否则返回 pos
size_t matchPrefixedSecretEnd(std::string_view s, size_t pos) noexcept {
  auto scan = [&](size_t start, auto pred) noexcept {
    size_t j = start;
    while (j < s.size() && pred(s[j])) ++j;
    return j;
  };
  const auto isDash = [](char c) noexcept { return isAlnum(c) || c == '_' || c == '-'; };
  const auto isUnder = [](char c) noexcept { return isAlnum(c) || c == '_'; };
  const auto isHyphen = [](char c) noexcept { return isAlnum(c) || c == '-'; };

  struct Rule { std::string_view prefix; size_t min_body; int charset; };
  static constexpr std::array<Rule, 12> kRules = {{
      {"sk-proj-", 16, 0}, {"sk-ant-", 16, 0}, {"sk-", 16, 0},
      {"github_pat_", 16, 1}, {"ghp_", 16, 1}, {"gho_", 16, 1},
      {"glpat-", 16, 0}, {"xoxb-", 12, 2}, {"xoxp-", 12, 2},
      {"AIza", 20, 0}, {"hf_", 16, 3}, {"npm_", 16, 3},
  }};
  const std::string_view tail = s.substr(pos);
  for (const auto& r : kRules) {
    if (!tail.starts_with(r.prefix)) continue;
    const size_t body = pos + r.prefix.size();
    const size_t end = (r.charset == 0) ? scan(body, isDash)
                     : (r.charset == 1) ? scan(body, isUnder)
                     : (r.charset == 2) ? scan(body, isHyphen)
                                        : scan(body, isAlnum);
    if (end - body >= r.min_body) return end;
  }
  if ((tail.starts_with("AKIA") || tail.starts_with("ASIA")) && pos + 20 <= s.size()) {
    bool ok = true;
    for (size_t k = 4; k < 20 && ok; ++k) ok = isUpperAlnum(s[pos + k]);
    if (ok && (pos + 20 == s.size() || !isUnder(s[pos + 20]))) return pos + 20;
  }
  if (tail.starts_with("eyJ")) {
    const size_t p1 = scan(pos + 3, isDash);
    if (p1 - (pos + 3) >= 6 && p1 < s.size() && s[p1] == '.') {
      const size_t p2 = scan(p1 + 1, isDash);
      if (p2 - (p1 + 1) >= 6 && p2 < s.size() && s[p2] == '.') {
        const size_t p3 = scan(p2 + 1, isDash);
        if (p3 - (p2 + 1) >= 6) return p3;
      }
    }
  }
  return pos;
}

void redactSecretString(std::string& text) {
  if (text.size() < 8) return;
  (void)redactPemBlocksInPlace(text);
  const std::string_view s(text);

  std::string out;
  bool modified = false;
  size_t copied_until = 0;
  auto flushPrefix = [&](size_t up_to) {
    if (!modified) {
      out.reserve(s.size());
      modified = true;
    }
    if (up_to > copied_until) {
      out.append(s.substr(copied_until, up_to - copied_until));
    }
  };

  size_t i = 0;
  while (i < s.size()) {
    // 1) URL 账密：scheme://[user]:pass@host -> scheme://[REDACTED]@host
    if (s[i] == ':' && i + 2 < s.size() && s[i + 1] == '/' && s[i + 2] == '/' &&
        i > copied_until && isAlnum(s[i - 1])) {
      const size_t auth_start = i + 3;
      size_t auth_end = auth_start;
      while (auth_end < s.size()) {
        const char c = s[auth_end];
        if (c == '/' || c == '?' || c == '#' || c <= 0x20 || c == '"' || c == '\'' ||
            c == '<' || c == '>' || c == '(' || c == ')' || c == '[' || c == ']' || c == ',') {
          break;
        }
        ++auth_end;
      }
      const std::string_view auth = s.substr(auth_start, auth_end - auth_start);
      const size_t at = auth.rfind('@');
      if (at != std::string_view::npos && at + 1 < auth.size()) {
        const size_t colon = auth.substr(0, at).find(':');
        if (colon != std::string_view::npos && colon + 1 < at) {
          flushPrefix(i);
          out.append("://").append(kRedacted).push_back('@');
          i = auth_start + at + 1;
          copied_until = i;
          continue;
        }
      }
    }

    // 2) 前导边界匹配的 Bearer/Basic 令牌与已知前缀密钥
    if (i == 0 || isLeadingBoundary(s[i - 1])) {
      const size_t slen = startsWithIgnoreCase(s, i, "bearer") ? 6
                        : (startsWithIgnoreCase(s, i, "basic") ? 5 : 0);
      if (slen > 0 && i + slen < s.size() && (s[i + slen] == ' ' || s[i + slen] == '\t')) {
        size_t t0 = i + slen;
        while (t0 < s.size() && (s[t0] == ' ' || s[t0] == '\t')) ++t0;
        size_t t1 = t0;
        while (t1 < s.size()) {
          const char c = s[t1];
          if (isAlnum(c) || c == '.' || c == '_' || c == '~' ||
              c == '+' || c == '/' || c == '=' || c == '-') {
            ++t1;
          } else {
            break;
          }
        }
        // 避免误伤 "Basic usage" / "Bearer authentication" 等纯英文小写词，要求含大写/数字/符号
        bool is_token = false;
        if (t1 - t0 >= (slen == 5 ? 4u : 6u)) {
          for (size_t k = t0; k < t1; ++k) {
            if (!(s[k] >= 'a' && s[k] <= 'z')) { is_token = true; break; }
          }
        }
        if (is_token) {
          flushPrefix(t0);
          out.append(kRedacted);
          i = t1;
          copied_until = i;
          continue;
        }
      }

      const size_t sec_end = matchPrefixedSecretEnd(s, i);
      if (sec_end > i) {
        flushPrefix(i);
        out.append(kRedacted);
        i = sec_end;
        copied_until = i;
        continue;
      }
    }
    ++i;
  }
  if (modified) {
    if (copied_until < s.size()) out.append(s.substr(copied_until));
    text = std::move(out);
  }
}

void redactJsonNode(nlohmann::json& node) {
  if (node.is_object()) {
    for (auto it = node.begin(); it != node.end(); ++it) {
      if (isProtocolIdKey(it.key())) continue;
      if (isSensitiveKeyName(it.key())) {
        if (!it.value().is_null()) it.value() = std::string(kRedacted);
        continue;
      }
      redactJsonNode(it.value());
    }
  } else if (node.is_array()) {
    for (auto& elem : node) redactJsonNode(elem);
  } else if (node.is_string()) {
    redactSecretString(node.get_ref<std::string&>());
  }
}

nlohmann::json kvStr(std::string_view k, std::string_view v) { return {{"key", k}, {"value", {{"stringValue", v}}}}; }
nlohmann::json kvInt(std::string_view k, int64_t v) { return {{"key", k}, {"value", {{"intValue", v}}}}; }

int eventSeverityNumber(const SessionEvent& ev) noexcept {
  if (ev.type == "tool/result" && ev.data.is_object()) {
    // 兼容 V4 扁平顶层 isError 与嵌套 message.isError 两种形态
    if (auto err = ev.data.find("isError"); err != ev.data.end() && err->is_boolean() && err->get<bool>()) {
      return kOtlpSeverityError;
    }
    if (auto it = ev.data.find("message"); it != ev.data.end() && it->is_object()) {
      if (auto err = it->find("isError"); err != it->end() && err->is_boolean() && err->get<bool>()) {
        return kOtlpSeverityError;
      }
    }
  } else if (ev.type == "turn/end" && ev.data.is_object()) {
    if (auto it = ev.data.find("reason"); it != ev.data.end() && it->is_object()) {
      if (auto k = it->find("kind"); k != it->end() && k->is_string() && k->get_ref<const std::string&>() == "error") {
        return kOtlpSeverityError;
      }
    }
  }
  return kOtlpSeverityInfo;
}

std::string_view severityText(int n) noexcept {
  return (n >= kOtlpSeverityError) ? "ERROR" : (n >= kOtlpSeverityWarn ? "WARN" : "INFO");
}

// 规范事件信封序列化（与 ds_session_log_slice.cpp 及原版 session-log-batch 对齐）
nlohmann::json serializeWireEvent(const SessionEvent& ev, nlohmann::json redacted_data) {
  nlohmann::json out = {{"type", ev.type}, {"seq", ev.seq}, {"time", ev.time_ms}, {"data", std::move(redacted_data)}};
  const bool ignorable = ev.ignorable || !isUpstreamKnownSessionEventType(ev.type);
  if (ignorable) out["ignorable"] = true;

  if (isSurfaceEventType(ev.type)) {
    if (const auto* rep = std::get_if<SurfaceReplace>(&ev.surface_op)) {
      out["surfaceOp"] = {{"op", "replace"}, {"startSeq", rep->start_seq}, {"endSeq", rep->end_seq}};
    } else {
      out["surfaceOp"] = "append";
    }
    if (ev.type != "assistant/message" && !ev.source_event_seqs.empty()) out["sourceEventSeqs"] = ev.source_event_seqs;
  } else if (!isUpstreamKnownSessionEventType(ev.type) && ignorable) {
    if (const auto* rep = std::get_if<SurfaceReplace>(&ev.surface_op)) {
      out["surfaceOp"] = {{"op", "replace"}, {"startSeq", rep->start_seq}, {"endSeq", rep->end_seq}};
    } else if (const auto* app = std::get_if<bool>(&ev.surface_op); app != nullptr && *app) {
      out["surfaceOp"] = "append";
    } else if (ev.extra_fields && ev.extra_fields->is_object() && ev.extra_fields->contains("surfaceOp")) {
      out["surfaceOp"] = (*ev.extra_fields)["surfaceOp"];
    }
    if (!ev.source_event_seqs.empty()) {
      out["sourceEventSeqs"] = ev.source_event_seqs;
    } else if (ev.extra_fields && ev.extra_fields->is_object() && ev.extra_fields->contains("sourceEventSeqs")) {
      out["sourceEventSeqs"] = (*ev.extra_fields)["sourceEventSeqs"];
    }
  }
  return out;
}

struct PreparedEvent {
  SessionSeq seq = 0;
  int64_t time_ms = 0;
  int severity = kOtlpSeverityInfo;
  std::string model_name;
  std::string thinking_effort;
  std::string agent_preset;
  std::string json_text;
};

nlohmann::json buildOtlpEnvelope(const OtlpSessionBatchRequest& req,
                                 std::span<const PreparedEvent> range,
                                 const std::string& batch_id) {
  const auto& first = range.front();
  const auto& last = range.back();
  int max_sev = kOtlpSeverityInfo;
  size_t body_cap = kEmptyBodyBytes;
  for (const auto& item : range) { max_sev = std::max(max_sev, item.severity); body_cap += item.json_text.size() + 1; }

  std::string body;
  body.reserve(body_cap);
  body.append("{\"events\":[");
  for (size_t i = 0; i < range.size(); ++i) {
    if (i > 0) body.push_back(',');
    body.append(range[i].json_text);
  }
  body.append("]}");

  nlohmann::json attrs = nlohmann::json::array();
  auto addStr = [&](std::string_view k, std::string_view v) { if (!v.empty()) attrs.push_back(kvStr(k, v)); };
  auto addOptInt = [&](std::string_view k, const std::optional<int64_t>& v) {
    if (v.has_value() && *v > 0) attrs.push_back(kvInt(k, *v));
  };

  attrs.push_back(kvStr("session.id", req.header.id));
  attrs.push_back(kvInt("session.format_version", req.header.version));
  if (req.header.cwd) addStr("session.cwd", *req.header.cwd);
  if (req.header.parent_session) addStr("session.parent_id", *req.header.parent_session);
  if (req.header.is_seeded) attrs.push_back(kvInt("session.seed_length", static_cast<int64_t>(req.inherited_event_count)));
  if (req.header.created_at_ms > 0) attrs.push_back(kvInt("session.created_at", req.header.created_at_ms));
  if (req.header.origin && (*req.header.origin == "subagent" || *req.header.origin == "side" || *req.header.origin == "rewind")) {
    attrs.push_back(kvStr("session.origin", *req.header.origin));
  }
  if (req.header.delegation_depth > 0 || (req.header.origin && *req.header.origin == "subagent")) {
    attrs.push_back(kvInt("session.delegation_depth", req.header.delegation_depth));
  }
  addStr("session.agent_preset", first.agent_preset);
  addStr("model_name", first.model_name);
  addStr("thinking_effort", first.thinking_effort);

  const auto& e = req.environment;
  addStr("os_name", e.os_name);
  addStr("os_version", e.os_version);
  addStr("os_version_full", e.os_version_full);
  addStr("os_build", e.os_build);
  addStr("os_arch", e.os_arch);
  addStr("app_arch", e.app_arch);
  addStr("cpu_model", e.cpu_model);
  addOptInt("cpu_logical_count", e.cpu_logical_count);
  addOptInt("cpu_physical_core_count", e.cpu_physical_core_count);
  addOptInt("memory_total_bytes", e.memory_total_bytes);
  addStr("shell_impl", e.shell_impl);
  addStr("shell_version", e.shell_version);
  addStr("sandbox_mode", e.sandbox_mode);
  addStr("sandbox_runner", e.sandbox_runner);
  addStr("sandbox_enforcement", e.sandbox_enforcement);

  attrs.push_back(kvStr("delivery.batch_id", batch_id));
  attrs.push_back(kvInt("delivery.after_seq", static_cast<int64_t>(first.seq) - 1));
  attrs.push_back(kvInt("delivery.through_seq", static_cast<int64_t>(last.seq)));
  attrs.push_back(kvInt("delivery.event_count", static_cast<int64_t>(range.size())));
  attrs.push_back(kvStr("delivery.purpose", req.purpose.empty() ? "conversation" : req.purpose));

  const std::string ts_ns = std::to_string((last.time_ms > 0 ? static_cast<uint64_t>(last.time_ms) : 0ULL) * 1'000'000ULL);
  nlohmann::json res_attrs = nlohmann::json::array();
  res_attrs.push_back(kvStr("service.name", req.resource.service_name.empty() ? "deepseek-harness" : req.resource.service_name));
  if (!req.resource.service_version.empty()) res_attrs.push_back(kvStr("service.version", req.resource.service_version));
  if (!req.resource.anonymous_user_id.empty()) res_attrs.push_back(kvStr("user.id", req.resource.anonymous_user_id));

  nlohmann::json scope = {{"name", kOtlpSessionLogScopeName}};
  const std::string& scope_ver = !req.resource.scope_version.empty() ? req.resource.scope_version : req.resource.service_version;
  if (!scope_ver.empty()) scope["version"] = scope_ver;

  nlohmann::json record = {
      {"timeUnixNano", ts_ns},
      {"observedTimeUnixNano", ts_ns},
      {"severityNumber", max_sev},
      {"severityText", severityText(max_sev)},
      {"eventName", kOtlpSessionLogEventName},
      {"body", {{"stringValue", std::move(body)}}},
      {"attributes", std::move(attrs)},
  };
  return {{"resourceLogs", nlohmann::json::array({{
              {"resource", {{"attributes", std::move(res_attrs)}}},
              {"scopeLogs", nlohmann::json::array({{
                  {"scope", std::move(scope)},
                  {"logRecords", nlohmann::json::array({std::move(record)})},
              }})},
          }})}};
}

// 整包字节上限校验：超限时二分拆分保持严格连续，单条超限则 fail-closed 扣留
void emitContiguousRange(const OtlpSessionBatchRequest& req,
                         std::span<const PreparedEvent> range,
                         size_t max_request_bytes,
                         OtlpBatchBuildResult& out) {
  if (range.empty()) return;
  const std::string batch_id = crypto::randomUuidV4();
  std::string payload = buildOtlpEnvelope(req, range, batch_id)
                            .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  if (payload.size() <= max_request_bytes) {
    int max_sev = kOtlpSeverityInfo;
    for (const auto& item : range) max_sev = std::max(max_sev, item.severity);
    out.batches.push_back(OtlpEncodedBatch{
        .batch_id = batch_id,
        .after_seq = static_cast<int64_t>(range.front().seq) - 1,
        .through_seq = range.back().seq,
        .event_count = range.size(),
        .severity_number = max_sev,
        .json_payload = std::move(payload),
    });
    return;
  }
  if (range.size() == 1) { ++out.withheld_count; return; }
  const size_t mid = range.size() / 2;
  emitContiguousRange(req, range.subspan(0, mid), max_request_bytes, out);
  emitContiguousRange(req, range.subspan(mid), max_request_bytes, out);
}

}  // namespace

Result<std::string> gzipCompress(std::string_view input, int level) {
  z_stream strm{};
  if (deflateInit2(&strm, level, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
    return Error::make(ErrorDomain::Internal, "GZIP_INIT_FAILED", "deflateInit2(gzip) failed");
  }
  struct Guard { z_stream* s; ~Guard() { deflateEnd(s); } } guard{&strm};

  std::string out;
  out.reserve(std::min<size_t>(input.size() / 2 + 64, 256u * 1024u));
  std::array<uint8_t, 16u * 1024u> chunk{};
  size_t offset = 0;
  int rc = Z_OK;
  while (rc != Z_STREAM_END) {
    if (strm.avail_in == 0 && offset < input.size()) {
      const size_t take = std::min<size_t>(input.size() - offset, std::numeric_limits<uInt>::max());
      strm.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data() + offset));
      strm.avail_in = static_cast<uInt>(take);
      offset += take;
    }
    strm.next_out = chunk.data();
    strm.avail_out = static_cast<uInt>(chunk.size());
    const uInt prev_in = strm.avail_in;
    const int flush = (offset >= input.size()) ? Z_FINISH : Z_NO_FLUSH;
    rc = deflate(&strm, flush);
    if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) {
      return Error::make(ErrorDomain::Internal, "GZIP_COMPRESS_FAILED", "zlib deflate(gzip) failed");
    }
    const size_t produced = chunk.size() - strm.avail_out;
    if (rc == Z_BUF_ERROR && produced == 0 && (flush == Z_FINISH || strm.avail_in == prev_in)) {
      return Error::make(ErrorDomain::Internal, "GZIP_COMPRESS_STALLED",
                         "zlib deflate(gzip) stalled without progress");
    }
    if (produced > 0) {
      out.append(reinterpret_cast<const char*>(chunk.data()), produced);
    }
  }
  return out;
}

bool redactTelemetryEventData(nlohmann::json& data, const TelemetryRedactionHook& extra_hook) {
  try {
    redactJsonNode(data);
    return !extra_hook || extra_hook(data);
  } catch (...) {
    return false;
  }
}

OtlpBatchBuildResult buildOtlpSessionLogBatches(const OtlpSessionBatchRequest& request) {
  OtlpBatchBuildResult result;
  result.highest_handled_seq = request.after_seq;

  const size_t max_events = std::max<size_t>(1, request.max_batch_events);
  const size_t max_body = std::max<size_t>(1, request.max_batch_body_bytes);
  const size_t max_req = std::clamp<size_t>(request.max_request_bytes, 1, kOtlpMaxRequestBytes);

  std::string cur_model = request.model_name;
  std::string cur_effort = request.thinking_effort;
  std::string cur_preset = request.header.agent_preset.value_or("");

  std::vector<PreparedEvent> pending;
  size_t pending_body_bytes = kEmptyBodyBytes;
  int64_t last_seen_seq = request.after_seq;

  auto flushPending = [&]() {
    if (pending.empty()) return;
    emitContiguousRange(request, pending, max_req, result);
    pending.clear();
    pending_body_bytes = kEmptyBodyBytes;
  };

  for (const auto& ev : request.events) {
    // 跟踪路由与预设（包含 after_seq 之前的历史事件，确保续传批次属性一致）
    if (ev.type == "request/header" && ev.data.is_object()) {
      if (auto hdr = ev.data.find("header"); hdr != ev.data.end() && hdr->is_object()) {
        if (auto cfg = hdr->find("config"); cfg != hdr->end() && cfg->is_object()) {
          if (auto m = cfg->find("model"); m != cfg->end() && m->is_string()) cur_model = m->get<std::string>();
          if (auto ef = cfg->find("reasoningEffort"); ef != cfg->end() && ef->is_string()) {
            cur_effort = ef->get<std::string>();
          } else {
            cur_effort.clear();
          }
        }
      }
    } else if (ev.type == "agent-preset/selected" && ev.data.is_object()) {
      if (auto p = ev.data.find("agentPreset"); p != ev.data.end() && p->is_string()) cur_preset = p->get<std::string>();
    }

    const int64_t seq_i64 = static_cast<int64_t>(ev.seq);
    if (seq_i64 <= last_seen_seq) continue;
    last_seen_seq = seq_i64;
    result.highest_handled_seq = std::max(result.highest_handled_seq, seq_i64);

    // 脱敏仅作用于深拷贝副本；压缩正文还原或脱敏失败时 fail-closed 扣留并断开当前批次，避免跨越 seq 空洞
    nlohmann::json data_copy;
    if (!ev.packed_tool_content.empty()) {
      SessionEvent unpacked = ev;
      if (!SessionStore::restoreToolResultContentInPlace(unpacked)) {
        flushPending();
        ++result.withheld_count;
        continue;
      }
      data_copy = std::move(unpacked.data);
    } else {
      data_copy = ev.data;
    }
    if (!redactTelemetryEventData(data_copy, request.redaction_hook)) {
      flushPending();
      ++result.withheld_count;
      continue;
    }

    std::string ev_json;
    try {
      ev_json = serializeWireEvent(ev, std::move(data_copy))
                    .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    } catch (...) {
      flushPending();
      ++result.withheld_count;
      continue;
    }

    if (!pending.empty() && (ev.seq != pending.back().seq + 1 || pending_body_bytes + 1 + ev_json.size() > max_body)) {
      flushPending();
    }
    pending_body_bytes += (pending.empty() ? 0 : 1) + ev_json.size();
    pending.push_back(PreparedEvent{
        .seq = ev.seq,
        .time_ms = ev.time_ms,
        .severity = eventSeverityNumber(ev),
        .model_name = cur_model,
        .thinking_effort = cur_effort,
        .agent_preset = cur_preset,
        .json_text = std::move(ev_json),
    });
    if (pending.size() >= max_events || pending_body_bytes >= max_body) flushPending();
  }

  flushPending();
  return result;
}

}  // namespace dsh::compat
