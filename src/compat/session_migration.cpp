#include "compat/session_migration.h"

#include "compat/session_migration_internal.h"
#include "compat/session_store.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>

namespace dsh::compat::migration_detail {

void failMalformed(std::string message) {
  throw MigrationFailure{Error::make(ErrorDomain::Format, "SESSION_MIGRATION_MALFORMED", std::move(message))};
}

void failUnsupported(std::string message) {
  throw MigrationFailure{Error::make(ErrorDomain::Format, "SESSION_MIGRATION_UNSUPPORTED", std::move(message))};
}

bool isObject(const Json& v) noexcept { return v.is_object(); }

std::optional<int64_t> asSafeInteger(const Json& v) noexcept {
  if (v.is_number_unsigned()) {
    const uint64_t u = v.get<uint64_t>();
    if (u <= static_cast<uint64_t>(kMaxSafeInteger)) return static_cast<int64_t>(u);
    return std::nullopt;
  }
  if (v.is_number_integer()) {
    const int64_t i = v.get<int64_t>();
    if (i >= -kMaxSafeInteger && i <= kMaxSafeInteger) return i;
    return std::nullopt;
  }
  if (v.is_number_float()) {
    const double d = v.get<double>();
    if (std::isfinite(d) && std::trunc(d) == d && d >= -9007199254740991.0 && d <= 9007199254740991.0) {
      return static_cast<int64_t>(d);
    }
  }
  return std::nullopt;
}

std::optional<int64_t> asCount(const Json& v) noexcept {
  const auto n = asSafeInteger(v);
  if (n && *n >= 0) return n;
  return std::nullopt;
}

std::optional<std::string> asString(const Json& v) {
  if (v.is_string()) return v.get<std::string>();
  return std::nullopt;
}

const Json& requireObjectMember(const Json& obj, const char* key, const std::string& label) {
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_object()) failMalformed(label + " must be an object");
  return *it;
}

Json& requireObjectMember(Json& obj, const char* key, const std::string& label) {
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_object()) failMalformed(label + " must be an object");
  return *it;
}

int64_t requireSafeInteger(const Json& obj, const char* key, const std::string& label) {
  const auto it = obj.find(key);
  const auto n = it == obj.end() ? std::nullopt : asSafeInteger(*it);
  if (!n) failMalformed(label + " " + key + " must be a safe integer");
  return *n;
}

int64_t requireCount(const Json& obj, const char* key, const std::string& label) {
  const auto it = obj.find(key);
  const auto n = it == obj.end() ? std::nullopt : asCount(*it);
  if (!n) failMalformed(label + " " + key + " must be a non-negative safe integer");
  return *n;
}

std::string requireString(const Json& obj, const char* key, const std::string& label) {
  const auto it = obj.find(key);
  const auto s = it == obj.end() ? std::nullopt : asString(*it);
  if (!s) failMalformed(label + " " + key + " must be a string");
  return *s;
}

std::string eventLabel(const Json& ev) {
  std::string type = "<unknown>";
  if (ev.is_object()) {
    const auto it = ev.find("type");
    if (it != ev.end() && it->is_string()) type = it->get<std::string>();
  }
  std::string seq = "?";
  if (ev.is_object()) {
    const auto it = ev.find("seq");
    const auto n = it == ev.end() ? std::nullopt : asSafeInteger(*it);
    if (n) seq = std::to_string(*n);
  }
  return type + " at seq " + seq;
}

void checkExactKeys(const Json& obj, std::initializer_list<std::string_view> required,
                    std::initializer_list<std::string_view> optional, const std::string& label) {
  if (!obj.is_object()) failMalformed(label + " must be an object");
  for (const auto k : required) {
    if (!obj.contains(std::string(k))) failMalformed(label + " lacks required field " + std::string(k));
  }
  for (auto it = obj.begin(); it != obj.end(); ++it) {
    bool allowed = false;
    for (const auto k : required) {
      if (it.key() == k) { allowed = true; break; }
    }
    if (!allowed) {
      for (const auto k : optional) {
        if (it.key() == k) { allowed = true; break; }
      }
    }
    if (!allowed) failMalformed(label + " has unexpected field " + it.key());
  }
}

// ---------------------------------------------------------------------------
// v0/v1/v2 发布版事件 payload 成员表（原版 dispositions.ts 的冻结清单）
// ---------------------------------------------------------------------------

namespace {

struct PayloadRule {
  std::string_view type;
  std::initializer_list<std::string_view> required;
  std::initializer_list<std::string_view> optional;
};

const PayloadRule kRulesV0[] = {
    {"agent-preset/selected", {"agentPreset"}, {}},
    {"agent/inbox/spliced", {"target", "start", "inserted"}, {"removedCount", "outcome"}},
    {"approval/asked", {"id", "toolName"}, {"callId", "reason"}},
    {"approval/decided", {"id", "outcome"}, {}},
    {"approval/policy", {"policy"}, {"source"}},
    {"assistant/chunk", {"turn", "step", "chunk"}, {}},
    {"assistant/message", {"turn", "step", "message"}, {"usage", "interrupted"}},
    {"command/done", {"commandId", "kind"}, {"text", "sourceEventSeq"}},
    {"command/run", {"commandId", "name", "source"}, {"args"}},
    {"compaction/end", {"compactionId", "turn"}, {"sourceCommandId", "error"}},
    {"compaction/prune", {"shadowedRange", "shadowedSeqs", "shadowedTokenCount"}, {}},
    {"compaction/start", {"compactionId", "turn"}, {"sourceCommandId"}},
    {"compaction/summary",
     {"compactionId", "summary", "shadowedRange", "shadowedSeqs", "shadowedTokenCount", "provider", "model"},
     {"sourceCommandId", "maxTokens", "usage", "rawOutput", "llmStreamCall"}},
    {"feedback/record", {"text"}, {}},
    {"goal/change", {"kind", "version", "operation"},
     {"goal", "roundsStarted", "createdAt", "updatedAt", "cleared", "clearedAt"}},
    {"hook/invoked", {"turn", "point", "dialect", "handlerId"}, {"matcher"}},
    {"hook/result", {"turn", "point", "handlerId", "decision", "durationMs"}, {"exitCode", "stderrSummary"}},
    {"llm/retry", {"retryId", "turn", "step", "provider", "mode", "policyKey", "retry", "delayMs", "failure"},
     {"maxRetries"}},
    {"llm/retry-started", {"retryId", "turn", "step", "retry"}, {}},
    {"model/selection", {"provider", "model"}, {"reasoningEffort"}},
    {"permission/preset", {"preset"}, {}},
    {"plan/mode", {"active"}, {}},
    {"request/context", {"provider", "model"}, {"contextWindow"}},
    {"request/header", {"header", "reason"}, {"startsSeries"}},
    {"sandbox/mode", {"mode"}, {"source"}},
    {"schedule/change", {"version", "operation"}, {"schedule", "id", "acceptedAt"}},
    {"session-log-deepseek/delivery-accepted", {"sessionId", "throughSeq"}, {}},
    {"session/end-seed", {}, {}},
    {"session/title", {"title", "messageSeqs", "source"}, {}},
    {"session/title-llm-request", {"titleProvider", "messageSeqs", "route", "system", "messages", "maxTokens"}, {}},
    {"step/end", {"turn", "step"}, {}},
    {"step/start", {"turn", "step"}, {}},
    {"subagent/descriptor", {"version", "provider"},
     {"mode", "label", "agentProvider", "agentModel", "agentReasoningEffort", "persona", "toolFilter"}},
    {"subagent/model-selection-policy", {"allowedModels"}, {}},
    {"team/member", {"version", "teamId", "member"}, {}},
    {"team/message/delivered", {"version", "teamId", "messageId", "targetId"}, {}},
    {"team/message/queued", {"version", "teamId", "message"}, {}},
    {"team/task", {"version", "teamId", "task"}, {}},
    {"todo/write", {"todos"}, {}},
    {"tool-workflow/agent-end", {"runId", "seq", "outcome"}, {}},
    {"tool-workflow/agent-start", {"runId", "seq", "label", "childId"}, {"phase"}},
    {"tool-workflow/run-end", {"runId", "stopReason"}, {}},
    {"tool-workflow/run-start", {"runId", "name"}, {}},
    {"tool/call", {"turn", "step", "callId", "name", "arguments"}, {}},
    {"tool/code-dispatch", {"rootCallId", "parentCallId", "subCallId", "name", "arguments", "isError", "content"}, {}},
    {"tool/code-dispatch-start", {"rootCallId", "parentCallId", "subCallId", "name", "arguments"}, {}},
    {"tool/result", {"turn", "step", "message"}, {"error", "meta"}},
    {"turn/end", {"turn", "reason"}, {}},
    {"turn/start", {"turn"}, {}},
    {"user/message", {"role", "id", "content", "source"}, {}},
    {"web/deepseek-search-llm-request", {"endpoint", "apiVersion", "body"}, {}},
};

// v2 相对 v0 移除 assistant/chunk、旧 assistant/message、旧 delivery/end-seed，新增 assistant/attempt 与流式字段
const PayloadRule kRulesV2[] = {
    {"agent-preset/selected", {"agentPreset"}, {}},
    {"agent/inbox/spliced", {"target", "start", "inserted"}, {"removedCount", "outcome"}},
    {"approval/asked", {"id", "toolName"}, {"callId", "reason"}},
    {"approval/decided", {"id", "outcome"}, {}},
    {"approval/policy", {"policy"}, {"source"}},
    {"assistant/attempt", {"turn", "step", "stream"}, {}},
    {"assistant/message", {"turn", "step", "message", "stream"}, {"usage", "interrupted"}},
    {"command/done", {"commandId", "kind"}, {"text", "sourceEventSeq"}},
    {"command/run", {"commandId", "name", "source"}, {"args"}},
    {"compaction/end", {"compactionId", "turn"}, {"sourceCommandId", "error"}},
    {"compaction/prune", {"shadowedRange", "shadowedSeqs", "shadowedTokenCount"}, {}},
    {"compaction/start", {"compactionId", "turn"}, {"sourceCommandId"}},
    {"compaction/summary",
     {"compactionId", "summary", "shadowedRange", "shadowedSeqs", "shadowedTokenCount", "provider", "model"},
     {"sourceCommandId", "maxTokens", "usage", "rawOutput", "llmStreamCall"}},
    {"feedback/record", {"text"}, {}},
    {"goal/change", {"kind", "version", "operation"},
     {"goal", "roundsStarted", "createdAt", "updatedAt", "cleared", "clearedAt"}},
    {"hook/invoked", {"turn", "point", "dialect", "handlerId"}, {"matcher"}},
    {"hook/result", {"turn", "point", "handlerId", "decision", "durationMs"}, {"exitCode", "stderrSummary"}},
    {"llm/retry", {"retryId", "turn", "step", "provider", "mode", "policyKey", "retry", "delayMs", "failure"},
     {"maxRetries"}},
    {"llm/retry-started", {"retryId", "turn", "step", "retry"}, {}},
    {"model/selection", {"provider", "model"}, {"reasoningEffort"}},
    {"permission/preset", {"preset"}, {}},
    {"plan/mode", {"active"}, {}},
    {"request/context", {"provider", "model"}, {"contextWindow"}},
    {"request/header", {"header", "reason"}, {"startsSeries"}},
    {"sandbox/mode", {"mode"}, {"source"}},
    {"schedule/change", {"version", "operation"}, {"schedule", "id", "acceptedAt"}},
    {"session-log-deepseek/delivery-accepted", {"sessionId", "throughSeq"}, {"sessionFormatVersion"}},
    {"session/end-seed", {}, {"inherited"}},
    {"session/title", {"title", "messageSeqs", "source"}, {}},
    {"session/title-llm-request", {"titleProvider", "messageSeqs", "route", "system", "messages", "maxTokens"}, {}},
    {"step/end", {"turn", "step"}, {}},
    {"step/start", {"turn", "step"}, {}},
    {"subagent/descriptor", {"version", "provider"},
     {"mode", "label", "agentProvider", "agentModel", "agentReasoningEffort", "persona", "toolFilter"}},
    {"subagent/model-selection-policy", {"allowedModels"}, {}},
    {"team/member", {"version", "teamId", "member"}, {}},
    {"team/message/delivered", {"version", "teamId", "messageId", "targetId"}, {}},
    {"team/message/queued", {"version", "teamId", "message"}, {}},
    {"team/task", {"version", "teamId", "task"}, {}},
    {"todo/write", {"todos"}, {}},
    {"tool-workflow/agent-end", {"runId", "seq", "outcome"}, {}},
    {"tool-workflow/agent-start", {"runId", "seq", "label", "childId"}, {"phase"}},
    {"tool-workflow/run-end", {"runId", "stopReason"}, {}},
    {"tool-workflow/run-start", {"runId", "name"}, {}},
    {"tool/call", {"turn", "step", "callId", "name", "arguments"}, {}},
    {"tool/code-dispatch", {"rootCallId", "parentCallId", "subCallId", "name", "arguments", "isError", "content"}, {}},
    {"tool/code-dispatch-start", {"rootCallId", "parentCallId", "subCallId", "name", "arguments"}, {}},
    {"tool/result", {"turn", "step", "message"}, {"error", "meta"}},
    {"turn/end", {"turn", "reason"}, {}},
    {"turn/start", {"turn"}, {}},
    {"user/message", {"role", "id", "content", "source"}, {}},
    {"web/deepseek-search-llm-request", {"endpoint", "apiVersion", "body"}, {}},
};

template <size_t N>
const PayloadRule* findRule(const PayloadRule (&rules)[N], std::string_view type) {
  for (const auto& rule : rules) {
    if (rule.type == type) return &rule;
  }
  return nullptr;
}

}  // namespace

bool isReleasedV0EventType(std::string_view type) noexcept {
  for (const auto& rule : kRulesV0) {
    if (rule.type == type) return true;
  }
  return false;
}

bool isReleasedV2EventType(std::string_view type) noexcept {
  for (const auto& rule : kRulesV2) {
    if (rule.type == type) return true;
  }
  return false;
}

void checkHistoricalPayloadKeys(const Json& ev, int version) {
  const std::string type = requireString(ev, "type", "released Session event");
  const std::string label = "format v" + std::to_string(version) + " " + eventLabel(ev) + " data";
  const Json& data = requireObjectMember(ev, "data", "format v" + std::to_string(version) + " " + eventLabel(ev));
  if (version <= 1) {
    const PayloadRule* rule = findRule(kRulesV0, type);
    if (rule == nullptr) {
      failUnsupported("format v" + std::to_string(version) + " contains unknown historical event type \"" + type +
                      "\" at seq " + std::to_string(requireCount(ev, "seq", "released Session event")));
    }
    if (version == 1 && type == "session-log-deepseek/delivery-accepted") {
      checkExactKeys(data, {"sessionId", "throughSeq"}, {"sessionFormatVersion"}, label);
      return;
    }
    checkExactKeys(data, rule->required, rule->optional, label);
    return;
  }
  if (version == 2) {
    if (type == "feedback/message-put") {
      checkExactKeys(data, {"sessionId", "item"}, {}, label);
      return;
    }
    if (type == "feedback/message-delete") {
      checkExactKeys(data, {"sessionId", "messageId"}, {}, label);
      return;
    }
    const PayloadRule* rule = findRule(kRulesV2, type);
    if (rule == nullptr) {
      failUnsupported("format v2 to v3 cannot safely transform unclassified event " + type);
    }
    checkExactKeys(data, rule->required, rule->optional, label);
    return;
  }
  failMalformed("unsupported historical payload version " + std::to_string(version));
}

// ---------------------------------------------------------------------------
// 物理 header / 行解码
// ---------------------------------------------------------------------------

Json decodeLogicalHeader(int version, const Json& physical, uint64_t& inherited_count) {
  inherited_count = 0;
  if (!physical.is_object()) failMalformed("Session header must be a JSON object");
  const std::string ver_label = "released v" + std::to_string(version) + " physical header";
  if (version <= 1) {
    checkExactKeys(physical, {"type", "version", "id", "createdAt", "delegationDepth"},
                   {"cwd", "parentSession", "seedLength", "origin", "agentPreset"}, ver_label);
    if (!physical.contains("type") || physical["type"] != "session") failMalformed("expected released v" + std::to_string(version) + " physical Session header");
    if (!physical.contains("version") || asSafeInteger(physical["version"]) != std::optional<int64_t>(version)) {
      failMalformed("expected released v" + std::to_string(version) + " physical Session header");
    }
    if (!physical.contains("id") || !physical["id"].is_string()) failMalformed(ver_label + " id must be a string");
    const int64_t created_at = requireCount(physical, "createdAt", ver_label);
    const int64_t delegation_depth = requireCount(physical, "delegationDepth", ver_label);
    bool seeded = false;
    if (physical.contains("seedLength")) {
      seeded = true;
      inherited_count = static_cast<uint64_t>(requireCount(physical, "seedLength", ver_label));
    }
    for (const char* key : {"cwd", "parentSession", "agentPreset"}) {
      if (physical.contains(key) && !physical[key].is_string()) failMalformed(ver_label + " " + key + " must be a string");
    }
    if (physical.contains("origin") && physical["origin"] != "subagent") {
      failMalformed("released v" + std::to_string(version) + " header origin must be \"subagent\"");
    }
    Json logical = {{"version", version},
                    {"id", physical["id"]},
                    {"createdAt", created_at},
                    {"isSeeded", seeded},
                    {"delegationDepth", delegation_depth}};
    for (const char* key : {"cwd", "parentSession", "origin", "agentPreset"}) {
      if (physical.contains(key)) logical[key] = physical[key];
    }
    return logical;
  }
  if (version == 2 || version == 3) {
    checkExactKeys(physical, {"type", "version", "id", "createdAt", "isSeeded", "delegationDepth"},
                   {"cwd", "parentSession", "origin", "agentPreset"}, ver_label);
    if (!physical.contains("type") || physical["type"] != "session") failMalformed(ver_label);
    if (!physical.contains("version") || asSafeInteger(physical["version"]) != std::optional<int64_t>(version)) {
      failMalformed(ver_label);
    }
    if (!physical.contains("id") || !physical["id"].is_string()) failMalformed(ver_label + " id must be a string");
    const int64_t created_at = requireCount(physical, "createdAt", ver_label);
    const int64_t delegation_depth = requireCount(physical, "delegationDepth", ver_label);
    if (!physical.contains("isSeeded") || !physical["isSeeded"].is_boolean()) failMalformed(ver_label + " isSeeded must be boolean");
    for (const char* key : {"cwd", "parentSession", "agentPreset"}) {
      if (physical.contains(key) && !physical[key].is_string()) failMalformed(ver_label + " " + key + " must be a string");
    }
    if (physical.contains("origin") && physical["origin"] != "subagent") {
      failMalformed("released v" + std::to_string(version) + " header origin must be \"subagent\"");
    }
    Json logical = {{"version", version},
                    {"id", physical["id"]},
                    {"createdAt", created_at},
                    {"isSeeded", physical["isSeeded"]},
                    {"delegationDepth", delegation_depth}};
    for (const char* key : {"cwd", "parentSession", "origin", "agentPreset"}) {
      if (physical.contains(key)) logical[key] = physical[key];
    }
    return logical;
  }
  failUnsupported("Session migration only accepts v0 through v3 input");
}

namespace {

// v0/v1 的 sourceEventSeqs 使用 [start, end] 区间压缩；展开后必须是唯一且更早的 seq
std::vector<int64_t> decodeSeqRanges(const Json& value, uint64_t max_entries) {
  if (!value.is_array()) failMalformed("sourceEventSeqs must be an array");
  std::vector<int64_t> out;
  bool has_range = false;
  for (const auto& entry : value) {
    if (entry.is_array()) {
      if (entry.size() != 2) failMalformed("sourceEventSeqs range must be a [start, end] pair");
      const auto start = asCount(entry[0]);
      const auto end = asCount(entry[1]);
      if (!start || !end) failMalformed("sourceEventSeqs range bounds must be non-negative integers");
      if (*end < *start) failMalformed("sourceEventSeqs range exceeds its event seq");
      const uint64_t length = static_cast<uint64_t>(*end - *start) + 1u;
      if (out.size() > max_entries || length > max_entries - out.size()) failMalformed("sourceEventSeqs range exceeds its event seq");
      for (int64_t s = *start; s <= *end; ++s) out.push_back(s);
      has_range = true;
    } else {
      const auto seq = asCount(entry);
      if (!seq) failMalformed("sourceEventSeqs member must be a non-negative integer");
      if (out.size() >= max_entries) failMalformed("sourceEventSeqs exceeds its event seq");
      out.push_back(*seq);
    }
  }
  std::set<int64_t> seen;
  for (const auto s : out) {
    if (s < 0 || static_cast<uint64_t>(s) >= max_entries || !seen.insert(s).second) {
      failMalformed("sourceEventSeqs ranges must contain unique earlier seqs");
    }
  }
  if (has_range) {
    for (size_t i = 1; i < out.size(); ++i) {
      if (out[i] <= out[i - 1]) failMalformed("sourceEventSeqs ranges must be strictly increasing");
    }
  }
  return out;
}

bool addSafe(int64_t a, int64_t b, int64_t& out) noexcept {
  if (b > 0 && a > kMaxSafeInteger - b) return false;
  if (b < 0 && a < -kMaxSafeInteger - b) return false;
  out = a + b;
  return out >= -kMaxSafeInteger && out <= kMaxSafeInteger;
}

Json decodeReleasedEventRow(const Json& row, uint64_t expected_seq, int version) {
  const std::string label = "released Session row " + std::to_string(expected_seq);
  checkExactKeys(row, {"type", "seq", "time", "data"}, {"ignorable", "sourceEventSeqs", "surfaceOp"}, label);
  (void)requireString(row, "type", label);
  const int64_t seq = requireCount(row, "seq", label);
  if (static_cast<uint64_t>(seq) != expected_seq) {
    failMalformed("released Session row has seq gap (expected " + std::to_string(expected_seq) + ", got " +
                  std::to_string(seq) + ")");
  }
  requireSafeInteger(row, "time", label);
  if (!row.contains("data") || !row["data"].is_object()) failMalformed("released v" + std::to_string(version) + " event data must be an object");
  if (row.contains("ignorable") && row["ignorable"] != true) failMalformed("released Session event ignorable must be true when present");
  Json ev = row;
  if (row.contains("sourceEventSeqs")) ev["sourceEventSeqs"] = decodeSeqRanges(row["sourceEventSeqs"], static_cast<uint64_t>(seq));
  if (row.contains("surfaceOp")) {
    const Json& op = row["surfaceOp"];
    if (op.is_string()) {
      if (op != "append") failMalformed(label + " surfaceOp must be append or replace");
    } else if (op.is_object()) {
      checkExactKeys(op, {"op", "start", "end"}, {}, label + " surfaceOp");
      if (op["op"] != "replace") failMalformed(label + " surfaceOp must replace");
      const auto start = asCount(op["start"]);
      const auto end = asCount(op["end"]);
      if (!start || !end || static_cast<uint64_t>(*start) >= static_cast<uint64_t>(seq) || static_cast<uint64_t>(*end) >= static_cast<uint64_t>(seq)) {
        failMalformed(label + " has an invalid surface replacement");
      }
    } else {
      failMalformed(label + " surfaceOp must be append or a replacement object");
    }
  }
  return ev;
}

// v0/v1 物理打包行 → 逻辑 compact run（不展开成 assistant/chunk，保留 run 边界供 v1→v2 使用）
Item decodePackedRun(const Json& row, uint64_t expected_seq) {
  const std::string rtype = row.at("type").get<std::string>();
  const std::string label = "released " + rtype + " row " + std::to_string(expected_seq);
  checkExactKeys(row, {"type", "seq0", "time0", "data"}, {}, "released " + rtype + " row");
  const int64_t seq0 = requireCount(row, "seq0", label);
  const int64_t time0 = requireSafeInteger(row, "time0", label);
  if (static_cast<uint64_t>(seq0) != expected_seq) {
    failMalformed("released Session row has seq gap (expected " + std::to_string(expected_seq) + ", got " +
                  std::to_string(seq0) + ")");
  }
  const Json& data = requireObjectMember(row, "data", label + " data");
  const bool tool = rtype == "tool-call-chunks";
  if (tool) {
    checkExactKeys(data, {"turn", "step", "index", "id", "dt", "args"}, {"name"}, label + " data");
  } else {
    checkExactKeys(data, {"turn", "step", "index", "dt", "texts"}, {}, label + " data");
  }
  const Json& payload = data[tool ? "args" : "texts"];
  if (!payload.is_array() || payload.empty()) failMalformed(label + " payload must be a non-empty string array");
  for (const auto& member : payload) {
    if (!member.is_string()) failMalformed(label + " payload must be a non-empty string array");
  }
  const Json& gaps = data["dt"];
  if (!gaps.is_array() || gaps.size() + 1 != payload.size()) failMalformed(label + " dt length must match its payload");
  int64_t last_time = time0;
  for (const auto& gap : gaps) {
    const auto g = asSafeInteger(gap);
    if (!g) failMalformed(label + " dt member must be a safe integer");
    int64_t next = 0;
    if (!addSafe(last_time, *g, next)) failMalformed(label + " member time must stay a safe integer");
    last_time = next;
  }
  const int64_t turn = requireCount(data, "turn", label + " data");
  const int64_t step = requireCount(data, "step", label + " data");
  const int64_t index = requireCount(data, "index", label + " data");
  if (tool) {
    if (!data.contains("id") || !data["id"].is_string() || data["id"].get_ref<const std::string&>().empty()) {
      failMalformed(label + " id must be a non-empty string");
    }
    if (data.contains("name") && !data["name"].is_string()) failMalformed(label + " name must be a string");
  }
  ChunkRun run;
  run.turn = turn;
  run.step = step;
  run.first_seq = static_cast<uint64_t>(seq0);
  run.event_count = static_cast<uint64_t>(payload.size());
  run.last_time = last_time;
  Json record = {{"type", rtype}, {"time0", time0}, {"index", index}, {"dt", gaps}};
  if (tool) {
    record["id"] = data["id"];
    if (data.contains("name")) record["name"] = data["name"];
    record["args"] = payload;
  } else {
    record["texts"] = payload;
  }
  run.record = std::move(record);
  Item item;
  item.run = std::move(run);
  return item;
}

Json decodeModernRow(const Json& row, uint64_t expected_seq, int version) {
  const std::string label = "released v" + std::to_string(version) + " row " + std::to_string(expected_seq);
  checkExactKeys(row, {"type", "seq", "time", "data"}, {"ignorable", "sourceEventSeqs", "surfaceOp"}, label);
  (void)requireString(row, "type", label);
  const int64_t seq = requireCount(row, "seq", label);
  if (static_cast<uint64_t>(seq) != expected_seq) {
    failMalformed(label + " has seq gap (expected " + std::to_string(expected_seq) + ", got " + std::to_string(seq) + ")");
  }
  requireSafeInteger(row, "time", label);
  if (!row.contains("data") || !row["data"].is_object()) failMalformed(label + " data must be an object");
  if (row.contains("ignorable") && row["ignorable"] != true) failMalformed(label + " ignorable must be true when present");
  Json ev = row;
  if (row.contains("sourceEventSeqs")) ev["sourceEventSeqs"] = decodeSeqRanges(row["sourceEventSeqs"], static_cast<uint64_t>(seq));
  return ev;
}

}  // namespace

std::vector<Item> decodePhysicalRows(int version, const Json& header, const std::vector<Json>& rows) {
  std::vector<Item> out;
  out.reserve(rows.size());
  uint64_t count = 0;
  for (const auto& row : rows) {
    if (!row.is_object()) failMalformed("released Session row " + std::to_string(count) + " must be a JSON object");
    std::string type;
    if (row.contains("type") && row["type"].is_string()) type = row["type"].get<std::string>();
    if (version <= 1 && (type == "text-chunks" || type == "reasoning-chunks" || type == "tool-call-chunks")) {
      Item item = decodePackedRun(row, count);
      count += item.run->event_count;
      out.push_back(std::move(item));
    } else if (version <= 1) {
      out.push_back(Item{decodeReleasedEventRow(row, count, version), std::nullopt});
      ++count;
    } else {
      out.push_back(Item{decodeModernRow(row, count, version), std::nullopt});
      ++count;
    }
  }
  (void)header;
  return out;
}


// ---------------------------------------------------------------------------
// v0 → v1：发布版 v0 历史归一化（原版 session-format-v0-to-v1/src/migration.ts）
// ---------------------------------------------------------------------------

namespace {

struct V0State {
  std::map<uint64_t, std::string> message_ids;
  std::map<std::string, std::string> retry_ids;
  std::optional<std::string> compaction_id;
};

std::string legacyMessageId(const std::string& session_id, int64_t seq) {
  return "legacy-message:" + session_id + ":" + std::to_string(seq);
}

bool nonEmptyString(const Json& v) { return v.is_string() && !v.get_ref<const std::string&>().empty(); }

Json normalizeReleasedV0Event(Json ev, const std::string& session_id, V0State& st) {
  const int64_t seq = requireCount(ev, "seq", "released Session row");
  const std::string seq_text = std::to_string(seq);
  const std::string malformed_prefix = "session \"" + session_id + "\" contains malformed pre-react-loop ";
  if (!ev.contains("data") || !ev["data"].is_object()) failMalformed("released v0 event data must be an object");
  std::string type = ev["type"].get<std::string>();

  // compact/* 历史事件名统一为 compaction/*
  if (type == "compact/start") { ev["type"] = "compaction/start"; type = "compaction/start"; }
  else if (type == "compact/summary") { ev["type"] = "compaction/summary"; type = "compaction/summary"; }
  else if (type == "compact/end") { ev["type"] = "compaction/end"; type = "compaction/end"; }
  else if (type == "compact/prune") { ev["type"] = "compaction/prune"; type = "compaction/prune"; }

  // 拒绝无保真迁移的旧事件与旧 request/header fallback 原因
  if (type == "request/header-delta" || type == "mode/set") {
    failUnsupported("session \"" + session_id + "\" contains unsupported legacy " + type + " event at seq " + seq_text);
  }
  if (type == "request/header") {
    const Json& d = ev["data"];
    if (d.contains("reason") && d["reason"].is_string() && d["reason"] == "fallback") {
      failUnsupported("session \"" + session_id + "\" contains unsupported request/header reason \"fallback\" at seq " + seq_text);
    }
  }

  // turn/start：移除 trigger，只保留 turn
  if (type == "turn/start") {
    if (ev["data"].contains("trigger")) {
      Json& d = ev["data"];
      checkExactKeys(d, {"turn", "trigger"}, {}, "turn/start data");
      const int64_t turn = requireCount(d, "turn", "turn/start data");
      const Json& trigger = d["trigger"];
      if (!trigger.is_object()) failMalformed(malformed_prefix + "turn/start at seq " + seq_text);
      const auto kind = trigger.contains("kind") ? asString(trigger["kind"]) : std::nullopt;
      if (turn < 1 || !kind || kind->empty()) failMalformed(malformed_prefix + "turn/start at seq " + seq_text);
      ev["data"] = Json{{"turn", turn}};
    }
  }

  // turn/end：旧 aborted/disposed/error 原因归一到现行 reason 形状
  if (type == "turn/end") {
    Json& d = ev["data"];
    checkExactKeys(d, {"turn", "reason"}, {}, "turn/end data");
    const int64_t turn = requireCount(d, "turn", "turn/end data");
    if (turn < 1) failMalformed(malformed_prefix + "turn/end at seq " + seq_text);
    if (!d.contains("reason") || !d["reason"].is_object()) failMalformed(malformed_prefix + "turn/end at seq " + seq_text);
    Json& reason = d["reason"];
    const auto kind = reason.contains("kind") ? asString(reason["kind"]) : std::nullopt;
    if (!kind) failMalformed(malformed_prefix + "turn/end at seq " + seq_text);
    if (*kind == "completed" || *kind == "blocked" || *kind == "max-tokens" || *kind == "interrupted") {
      checkExactKeys(reason, {"kind"}, {}, "turn/end " + seq_text + " reason");
    } else if (*kind == "aborted") {
      if (!reason.contains("reason")) {
        checkExactKeys(reason, {"kind"}, {}, "turn/end " + seq_text + " reason");
        d["reason"] = Json{{"kind", "aborted"}, {"reason", {{"kind", "legacy"}}}};
      }
    } else if (*kind == "disposed") {
      checkExactKeys(reason, {"kind"}, {}, "turn/end " + seq_text + " reason");
      d["reason"] = Json{{"kind", "aborted"}, {"reason", {{"kind", "disposed"}}}};
    } else if (*kind == "error") {
      if (!reason.contains("error")) {
        (void)requireCount(reason, "step", "turn/end " + seq_text + " reason");
        if (reason.contains("failure")) {
          checkExactKeys(reason, {"kind", "step", "failure"}, {}, "turn/end " + seq_text + " reason");
          const Json& failure = reason["failure"];
          checkExactKeys(failure, {"message", "code"}, {"status", "providerRetryAfterMs", "requestId"},
                         "turn/end " + seq_text + " failure");
          if (!failure["message"].is_string() || !failure["code"].is_string()) {
            failMalformed(malformed_prefix + "turn/end at seq " + seq_text);
          }
          d["reason"] = Json{{"kind", "error"}, {"error", failure}};
        } else {
          checkExactKeys(reason, {"kind", "step", "message"}, {"code"}, "turn/end " + seq_text + " reason");
          if (!reason["message"].is_string() || (reason.contains("code") && !reason["code"].is_string())) {
            failMalformed(malformed_prefix + "turn/end at seq " + seq_text);
          }
          const std::string code = reason.contains("code") ? reason["code"].get<std::string>() : "UNKNOWN";
          d["reason"] = Json{{"kind", "error"}, {"error", {{"message", reason["message"]}, {"code", code}}}};
        }
      }
    }
  }

  // request/header：删除已被现行 header 取代的 messagePrefix 副本
  if (type == "request/header") {
    Json& d = ev["data"];
    if (!d.contains("header") || !d["header"].is_object()) failMalformed("request/header " + seq_text + " header must be an object");
    Json& header = d["header"];
    if (header.contains("messagePrefix")) {
      if (!header["messagePrefix"].is_array()) {
        failMalformed("session \"" + session_id + "\" contains malformed legacy request/header messagePrefix at seq " + seq_text);
      }
      header.erase("messagePrefix");
    }
  }

  // steering/message → user/message（包装消息或旧扁平消息）
  if (type == "steering/message") {
    Json& d = ev["data"];
    if (d.contains("message")) {
      checkExactKeys(d, {"turn", "message"}, {}, "steering/message " + seq_text + " data");
      (void)requireCount(d, "turn", "steering/message " + seq_text + " data");
      ev["data"] = d["message"];
    } else {
      checkExactKeys(d, {"turn", "content", "source"}, {}, "steering/message " + seq_text + " data");
      (void)requireCount(d, "turn", "steering/message " + seq_text + " data");
      d.erase("turn");
      d["id"] = legacyMessageId(session_id, seq);
      d["role"] = "user";
      ev["data"] = d;
    }
    ev["type"] = "user/message";
    type = "user/message";
  }

  // llm/retry：缺失 retryId 的旧重试链补确定性 id（同一 [turn,step,provider,policyKey] 链共享）
  if (type == "llm/retry") {
    Json& d = ev["data"];
    const char* chain_fields[] = {"turn", "step", "provider", "policyKey"};
    Json key_parts = Json::array();
    for (const char* k : chain_fields) key_parts.push_back(d.contains(k) ? d[k] : Json(nullptr));
    const std::string chain = key_parts.dump();
    if (d.contains("retryId")) {
      if (nonEmptyString(d["retryId"])) st.retry_ids[chain] = d["retryId"].get<std::string>();
    } else {
      std::string id;
      if (const auto it = st.retry_ids.find(chain); it != st.retry_ids.end()) id = it->second;
      else id = "legacy-retry:" + session_id + ":" + seq_text;
      st.retry_ids[chain] = id;
      d["retryId"] = id;
    }
  }

  // compaction 分组：缺 compactionId 的旧日志补确定性 id，并回填到所属 summary/end/compact 检查点消息
  if (type == "session/end-seed") {
    st.compaction_id.reset();
  } else if (type == "compaction/start") {
    Json& d = ev["data"];
    if (d.contains("compactionId")) {
      if (nonEmptyString(d["compactionId"])) st.compaction_id = d["compactionId"].get<std::string>();
    } else {
      const std::string id = "legacy-compaction:" + session_id + ":" + seq_text;
      st.compaction_id = id;
      d["compactionId"] = id;
    }
  } else if (st.compaction_id.has_value()) {
    if (type == "compaction/summary" || type == "compaction/end") {
      Json& d = ev["data"];
      if (!d.contains("compactionId")) d["compactionId"] = *st.compaction_id;
      if (type == "compaction/end") st.compaction_id.reset();
    } else if (type == "user/message") {
      Json& d = ev["data"];
      if (d.contains("source") && d["source"].is_object()) {
        Json& source = d["source"];
        if (source.contains("kind") && source["kind"] == "plugin" && source.contains("plugin") && source["plugin"] == "compact" &&
            !source.contains("compactionId")) {
          source["compactionId"] = *st.compaction_id;
        }
      }
    }
  }

  // 旧消息形状补齐现行包装（确定性 message id）
  if (type == "user/message") {
    Json& d = ev["data"];
    if (!d.contains("id") && !d.contains("role") && !d.contains("message") && d.contains("content") && d.contains("source")) {
      d["id"] = legacyMessageId(session_id, seq);
      d["role"] = "user";
    }
  } else if (type == "assistant/message") {
    Json& d = ev["data"];
    if (!d.contains("message") && d.contains("content") && d.contains("provenance")) {
      Json content = d["content"];
      Json provenance = d["provenance"];
      if (!provenance.is_object()) failMalformed(malformed_prefix + "assistant/message at seq " + seq_text);
      d.erase("content");
      d.erase("provenance");
      provenance["kind"] = "model";
      Json message = {{"id", legacyMessageId(session_id, seq)}, {"role", "assistant"}, {"content", content}, {"source", provenance}};
      d["message"] = std::move(message);
    }
  } else if (type == "tool/result") {
    Json& d = ev["data"];
    if (!d.contains("message") && d.contains("callId") && d.contains("content") && d.contains("isError") &&
        d["callId"].is_string() && d["isError"].is_boolean()) {
      const std::string call_id = d["callId"].get<std::string>();
      const Json content = d["content"];
      const Json is_error = d["isError"];
      d.erase("callId");
      d.erase("content");
      d.erase("isError");
      std::optional<std::string> message_id;
      const auto op = ev.find("surfaceOp");
      if (op != ev.end() && op->is_object() && op->contains("op") && (*op)["op"] == "replace" && op->contains("start")) {
        const auto inherited_id = asCount((*op)["start"]);
        if (inherited_id) {
          if (const auto it = st.message_ids.find(static_cast<uint64_t>(*inherited_id)); it != st.message_ids.end()) {
            message_id = it->second;
          }
        }
        if (!message_id) failMalformed("tool/result " + seq_text + " replacement cites a message without identity");
      } else {
        message_id = legacyMessageId(session_id, seq);
      }
      Json block = {{"type", "tool-result"}, {"toolCallId", call_id}, {"content", content}, {"isError", is_error}};
      Json message = {{"id", *message_id},
                      {"role", "user"},
                      {"content", Json::array({std::move(block)})},
                      {"source", {{"kind", "tool"}, {"callId", call_id}}}};
      d["message"] = std::move(message);
    }
  }

  // 归一后的 v0 payload 成员表校验（assistant/chunk 由后续阶段作为流事件处理）
  if (ev["type"] != "assistant/chunk") checkHistoricalPayloadKeys(ev, 0);

  // 记录消息 id，供旧 tool/result replacement 找到被替换消息的身份
  const Json& d = ev["data"];
  if (type == "user/message") {
    if (d.contains("id") && d["id"].is_string()) st.message_ids[static_cast<uint64_t>(seq)] = d["id"].get<std::string>();
  } else if (d.contains("message") && d["message"].is_object() && d["message"].contains("id") && d["message"]["id"].is_string()) {
    st.message_ids[static_cast<uint64_t>(seq)] = d["message"]["id"].get<std::string>();
  }
  return ev;
}

}  // namespace

std::vector<Item> migrateV0ToV1Stage(const Json& header, uint64_t inherited_count, std::vector<Item> items, uint64_t& out_inherited) {
  out_inherited = inherited_count;
  const std::string session_id = requireString(header, "id", "format v0 header");
  const bool has_parent = header.contains("parentSession");
  V0State st;
  for (auto& item : items) {
    if (item.run) continue;  // 打包 run 原样进入 v1，由 v1→v2 的 run 路径消费
    item.event = normalizeReleasedV0Event(std::move(item.event), session_id, st);
    if (item.event["type"] == "session-log-deepseek/delivery-accepted") {
      const Json& d = item.event["data"];
      const int64_t accepted = d.contains("sessionFormatVersion") ? requireCount(d, "sessionFormatVersion", "delivery-accepted data") : 0;
      const uint64_t seq = static_cast<uint64_t>(requireCount(item.event, "seq", "delivery-accepted"));
      const bool inherited = has_parent && seq < inherited_count;
      if (accepted == 0 && !inherited && (!d.contains("sessionId") || d["sessionId"] != session_id)) {
        failMalformed("current-generation delivery marker names the wrong Session");
      }
    }
  }
  return items;
}

// ---------------------------------------------------------------------------
// v4 目标不变量：确保迁移产物可被严格 v4 读取器加载
// ---------------------------------------------------------------------------

void assertV4Artifact(const Json& header, const std::vector<Json>& events, uint64_t inherited_count) {
  checkExactKeys(header, {"type", "version", "id", "createdAt", "isSeeded", "delegationDepth"},
                 {"cwd", "parentSession", "origin", "agentPreset"}, "format v4 header");
  if (header["type"] != "session") failMalformed("format v4 header type must be session");
  if (asSafeInteger(header["version"]) != std::optional<int64_t>(4)) failMalformed("expected format v4 header");
  if (!header["id"].is_string()) failMalformed("format v4 header id must be a string");
  (void)requireCount(header, "createdAt", "format v4 header");
  (void)requireCount(header, "delegationDepth", "format v4 header");
  if (!header["isSeeded"].is_boolean()) failMalformed("format v4 header isSeeded must be boolean");
  if (header.contains("origin") && !(header["origin"] == "subagent" || header["origin"] == "side" || header["origin"] == "rewind")) {
    failMalformed("format v4 header origin must be \"subagent\", \"side\", or \"rewind\"");
  }
  for (const char* key : {"cwd", "parentSession", "agentPreset"}) {
    if (header.contains(key) && !header[key].is_string()) failMalformed(std::string("format v4 header ") + key + " must be a string");
  }
  if (inherited_count > events.size()) failMalformed("format v4 inherited event count exceeds its events");
  const bool seeded = header["isSeeded"].get<bool>();
  if (!seeded && inherited_count != 0) failMalformed("unseeded format v4 Session has inherited events");
  std::optional<uint64_t> last_marker;
  for (size_t i = 0; i < events.size(); ++i) {
    const Json& ev = events[i];
    if (!ev.is_object()) failMalformed("format v4 event " + std::to_string(i) + " must be an object");
    const int64_t seq = requireCount(ev, "seq", "format v4 event " + std::to_string(i));
    if (static_cast<uint64_t>(seq) != i) failMalformed("format v4 event " + std::to_string(i) + " is not dense");
    const std::string type = requireString(ev, "type", "format v4 event " + std::to_string(i));
    const Json& data = requireObjectMember(ev, "data", "format v4 " + eventLabel(ev));
    requireSafeInteger(ev, "time", "format v4 " + eventLabel(ev));
    if (ev.contains("ignorable") && ev["ignorable"] != true) failMalformed("format v4 " + eventLabel(ev) + " ignorable must be true when present");
    if (type == "session/end-seed" && data.contains("inherited") && data["inherited"] == true) last_marker = static_cast<uint64_t>(i);
    if (isSurfaceEventType(type)) {
      checkExactKeys(ev, {"type", "seq", "time", "data"}, {"ignorable", "surfaceOp", "sourceEventSeqs"}, "format v4 " + eventLabel(ev));
      if (!ev.contains("surfaceOp")) failMalformed("format v4 " + eventLabel(ev) + " requires a surfaceOp marker");
      const Json& op = ev["surfaceOp"];
      if (op.is_string()) {
        if (op != "append") failMalformed("format v4 " + eventLabel(ev) + " surfaceOp must be append or replace");
      } else if (op.is_object()) {
        checkExactKeys(op, {"op", "startSeq", "endSeq"}, {}, "format v4 " + eventLabel(ev) + " surfaceOp");
        if (op["op"] != "replace") failMalformed("format v4 " + eventLabel(ev) + " requires exact replace fields op/startSeq/endSeq");
        const auto start = asCount(op["startSeq"]);
        const auto end = asCount(op["endSeq"]);
        if (!start || !end || static_cast<uint64_t>(*start) >= static_cast<uint64_t>(seq) ||
            static_cast<uint64_t>(*end) >= static_cast<uint64_t>(seq)) {
          failMalformed("format v4 " + eventLabel(ev) + " replacement endpoints must reference earlier events");
        }
      } else {
        failMalformed("format v4 " + eventLabel(ev) + " surfaceOp must be append or replace");
      }
      if (type == "assistant/message" && ev.contains("sourceEventSeqs")) {
        failMalformed("format v4 " + eventLabel(ev) + " embeds its stream and cannot carry sourceEventSeqs");
      }
      if (ev.contains("sourceEventSeqs")) {
        const Json& sources = ev["sourceEventSeqs"];
        if (!sources.is_array() || sources.empty()) failMalformed("format v4 " + eventLabel(ev) + " sourceEventSeqs must be a non-empty array");
        std::set<int64_t> seen;
        for (const auto& source : sources) {
          const auto n = asCount(source);
          if (!n || *n >= seq || !seen.insert(*n).second) {
            failMalformed("format v4 " + eventLabel(ev) + " sourceEventSeqs must be unique earlier seqs");
          }
        }
      }
    } else {
      checkExactKeys(ev, {"type", "seq", "time", "data"}, {"ignorable"}, "format v4 " + eventLabel(ev));
    }
    if (type == "tool/result") {
      const std::string subject = "format v4 " + eventLabel(ev);
      if (!data.contains("message") || !data["message"].is_object()) failMalformed(subject + " requires a first-class message");
      const Json& message = data["message"];
      if (!message.contains("id") || !message["id"].is_string() || message["id"].get_ref<const std::string&>().empty()) {
        failMalformed(subject + " requires a first-class message with a string id");
      }
      if (!message.contains("role") || message["role"] != "tool") failMalformed(subject + " requires a tool-role message");
      if (!message.contains("toolCallId") || !message["toolCallId"].is_string() ||
          message["toolCallId"].get_ref<const std::string&>().empty()) {
        failMalformed(subject + " requires a nonempty toolCallId");
      }
      if (!message.contains("source") || !message["source"].is_object() || message["source"].value("kind", std::string{}) != "tool" ||
          !message["source"].contains("callId") || message["source"]["callId"] != message["toolCallId"]) {
        failMalformed(subject + " requires toolCallId matching its tool source");
      }
      if (!message.contains("content") || !message["content"].is_array()) failMalformed(subject + " requires array content");
      for (const auto& block : message["content"]) {
        if (block.is_object() && block.contains("type") && block["type"] == "tool-result") {
          failMalformed(subject + " content must not contain a released tool-result wrapper");
        }
      }
      if (message.contains("isError") && !message["isError"].is_boolean()) failMalformed(subject + " isError must be boolean when present");
      if (data.contains("error") && !(message.contains("isError") && message["isError"] == true)) {
        failMalformed(subject + " carries error metadata for a non-error tool result");
      }
    }
  }
  if (seeded) {
    if (!last_marker.has_value() || *last_marker != inherited_count) {
      failMalformed("format v4 seeded header disagrees with its last inherited end-seed marker");
    }
  } else if (last_marker.has_value()) {
    failMalformed("format v4 unseeded Session contains an inherited end-seed marker");
  }
}

}  // namespace dsh::compat::migration_detail

namespace dsh::compat {

Result<MigratedSession> migrateSessionToV4(const nlohmann::json& physical_header,
                                           const std::vector<nlohmann::json>& physical_rows,
                                           const std::vector<nlohmann::json>& children) {
  using namespace migration_detail;
  try {
    if (!physical_header.is_object()) failMalformed("Session header must be a JSON object");
    const auto ver_it = physical_header.find("version");
    const auto ver = ver_it == physical_header.end() ? std::nullopt : asSafeInteger(*ver_it);
    if (!ver.has_value()) failMalformed("Session header lacks numeric version");
    if (*ver < 0 || *ver > 3) {
      failUnsupported("Session migration only accepts v0 through v3 input; got v" + std::to_string(*ver));
    }
    int version = static_cast<int>(*ver);
    uint64_t inherited_count = 0;
    Json header = decodeLogicalHeader(version, physical_header, inherited_count);
    std::vector<Item> items = decodePhysicalRows(version, header, physical_rows);
    uint64_t total = 0;
    for (const auto& item : items) total += item.run ? item.run->event_count : 1;
    if (version <= 1 && inherited_count > total) failMalformed("Session inheritedEventCount exceeds its event count");

    std::optional<uint64_t> known_cut;
    if (version <= 1) known_cut = inherited_count;  // v0/v1 物理 header 的 seedLength 即继承截止点
    std::vector<Json> events;
    if (version >= 2) {
      // v2/v3 直接输入：物理行已是逻辑事件，只需转换为普通事件向量
      events.reserve(items.size());
      for (const auto& item : items) events.push_back(item.event);
    }

    if (version == 0) {
      uint64_t v1_inherited = 0;
      items = migrateV0ToV1Stage(header, inherited_count, std::move(items), v1_inherited);
      header["version"] = 1;
      version = 1;
      known_cut = v1_inherited;
    }
    if (version == 1) {
      uint64_t v2_inherited = 0;
      events = migrateV1ToV2Stage(header, known_cut, std::move(items), v2_inherited);
      header["version"] = 2;
      version = 2;
      known_cut = v2_inherited;
    }
    if (version == 2) {
      uint64_t v3_inherited = 0;
      // 原版 v2→v3 的 migrateHeader：历史 agentPreset "code" 更名为 "ptc"
      if (header.contains("agentPreset") && header["agentPreset"] == "code") header["agentPreset"] = "ptc";
      events = migrateV2ToV3Stage(header, known_cut, std::move(events), v3_inherited);
      header["version"] = 3;
      version = 3;
      known_cut = v3_inherited;
    }
    if (version == 3) {
      uint64_t v4_inherited = 0;
      events = migrateV3ToV4Stage(header, known_cut, std::move(events), v4_inherited, children);
      header["version"] = 4;
      known_cut = v4_inherited;
    }
    if (!known_cut.has_value()) failMalformed("Session migration did not produce a v4 inherited event count");
    header["type"] = "session";
    assertV4Artifact(header, events, *known_cut);

    // 用 DSH-N 现有的严格 v4 读取器再次收敛：seq 密集、surface 标记、已知事件类型白名单
    auto parsed_header = SessionStore::parseHeaderLine(header.dump());
    if (!parsed_header) return parsed_header.error();
    MigratedSession result;
    result.header = std::move(parsed_header.value());
    result.inherited_event_count = *known_cut;
    result.events.reserve(events.size());
    for (size_t i = 0; i < events.size(); ++i) {
      auto parsed = SessionStore::parseEventLine(events[i].dump(), kSessionFormatVersion);
      if (!parsed) return parsed.error();
      if (parsed.value().seq != i) {
        return Error::make(ErrorDomain::Format, "SESSION_MIGRATION_MALFORMED",
                           "format v4 event " + std::to_string(i) + " is not dense after migration");
      }
      if (isSurfaceEventType(parsed.value().type) && std::holds_alternative<std::monostate>(parsed.value().surface_op)) {
        return Error::make(ErrorDomain::Format, "SESSION_MIGRATION_MALFORMED",
                           "format v4 " + parsed.value().type + " missing surfaceOp after migration");
      }
      result.events.push_back(std::move(parsed.value()));
    }
    return result;
  } catch (const MigrationFailure& failure) {
    return failure.error;
  } catch (const nlohmann::json::exception& e) {
    return Error::make(ErrorDomain::Format, "SESSION_MIGRATION_MALFORMED",
                       std::string("Session migration failed on malformed JSON: ") + e.what());
  }
}

}  // namespace dsh::compat
