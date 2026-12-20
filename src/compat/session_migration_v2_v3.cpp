#include "compat/session_migration_internal.h"

#include "base/crypto.h"

#include <set>
#include <string>

namespace dsh::compat::migration_detail {

namespace {

bool isV3SurfaceType(std::string_view type) {
  return type == "system/message" || type == "user/message" || type == "assistant/message" || type == "tool/result";
}

const std::set<std::string_view>& sourceKinds() {
  static const std::set<std::string_view> kKinds = {
      "user", "plugin", "model", "tool", "agent-instructions", "session-reference", "team-message", "goal",
      "skill-invocation", "skill-catalog", "coordinator", "subagent-report", "subagent-settled", "webhook",
      "agent-message"};
  return kKinds;
}

void assertV2MessageSource(const Json& message) {
  if (!message.contains("source") || !message["source"].is_object()) failMalformed("message source must be an object");
  const Json& source = message["source"];
  const auto kind = source.contains("kind") ? asString(source["kind"]) : std::nullopt;
  if (!kind || sourceKinds().count(*kind) == 0) failUnsupported("cannot safely transform unclassified message source");
  if (*kind == "agent-message") {
    checkExactKeys(source, {"kind", "form", "senderSessionId"}, {}, "agent-message source");
    if (!source.contains("form") || source["form"] != "relay" || !source.contains("senderSessionId") ||
        !source["senderSessionId"].is_string() || source["senderSessionId"].get_ref<const std::string&>().empty()) {
      failMalformed("agent-message source requires relay form and senderSessionId");
    }
  }
}

// 等价原版 payload.ts assertEvent(event, 2)：v2 源事件的信封、引用与 payload 成员准入
void assertV2Event(const Json& ev) {
  const std::string type = requireString(ev, "type", "format v2 event");
  const int64_t seq = requireCount(ev, "seq", "format v2 event");
  requireSafeInteger(ev, "time", "format v2 " + eventLabel(ev));
  if (ev.contains("ignorable") && ev["ignorable"] != true) failMalformed("ignorable must be true");
  checkHistoricalPayloadKeys(ev, 2);
  // 与 rc.4 payload.ts SURFACE_TYPES 对齐（其中含 system/message）。注意 v2 权威事件清单本身没有
  // system/message：它在上一行 checkHistoricalPayloadKeys 就以 unclassified 整体拒绝（rc.4 同样如此，
  // system/message 只在 v3 目标准入 assertV3Event 里才是合法 surface 类型，见本文件 isV3SurfaceType）。
  const bool surface = isV3SurfaceType(type);
  if (!surface) {
    checkExactKeys(ev, {"type", "seq", "time", "data"}, {"ignorable"}, "format v2 " + eventLabel(ev));
    return;
  }
  checkExactKeys(ev, {"type", "seq", "time", "data"}, {"ignorable", "sourceEventSeqs", "surfaceOp"}, "format v2 " + eventLabel(ev));
  if (!ev.contains("surfaceOp")) failMalformed(type + " requires surfaceOp");
  const Json& op = ev["surfaceOp"];
  if (op.is_string()) {
    if (op != "append") failMalformed("format v2 " + eventLabel(ev) + " surfaceOp must replace");
  } else if (op.is_object()) {
    checkExactKeys(op, {"op", "start", "end"}, {}, "format v2 " + eventLabel(ev) + " surfaceOp");
    if (op["op"] != "replace") failMalformed("format v2 " + eventLabel(ev) + " surfaceOp must replace");
    const auto start = asCount(op["start"]);
    const auto end = asCount(op["end"]);
    if (!start || !end || *start >= seq || *end >= seq) {
      failMalformed("format v2 " + eventLabel(ev) + " has an invalid surface replacement");
    }
  } else {
    failMalformed("format v2 " + eventLabel(ev) + " surfaceOp must be append or replace");
  }
  if (type == "assistant/message" && ev.contains("sourceEventSeqs")) {
    failMalformed("assistant/message " + std::to_string(seq) + " retains obsolete chunk references");
  }
  if (ev.contains("sourceEventSeqs")) {
    const Json& sources = ev["sourceEventSeqs"];
    if (!sources.is_array()) failMalformed("format v2 " + eventLabel(ev) + " sourceEventSeqs must be an array");
    std::set<int64_t> seen;
    for (const auto& item : sources) {
      const auto n = asCount(item);
      if (!n || *n >= seq || !seen.insert(*n).second) {
        failMalformed("format v2 " + eventLabel(ev) + " sourceEventSeqs must be unique earlier seqs");
      }
    }
    if (sources.empty() && type != "assistant/message") {
      failMalformed("format v2 " + eventLabel(ev) + " sourceEventSeqs must be non-empty");
    }
  }
  const Json& data = ev.at("data");
  if (type == "assistant/message" || type == "assistant/attempt") {
    if (requireCount(data, "turn", "format v2 " + eventLabel(ev) + " data") == 0 ||
        requireCount(data, "step", "format v2 " + eventLabel(ev) + " data") == 0) {
      failMalformed("format v2 " + eventLabel(ev) + " turn and step must be positive");
    }
  }
  if (type == "session/end-seed" && data.contains("inherited") && data["inherited"] != true) {
    failMalformed("session/end-seed inherited must be true");
  }
  if (type == "user/message") {
    assertV2MessageSource(data);
  } else if (type == "assistant/message" || type == "tool/result") {
    if (!data.contains("message") || !data["message"].is_object()) failMalformed(type + " requires a message");
    assertV2MessageSource(data["message"]);
  } else if (type == "agent/inbox/spliced" || type == "session/title-llm-request") {
    const char* key = type == "agent/inbox/spliced" ? "inserted" : "messages";
    if (!data.contains(key) || !data[key].is_array()) failMalformed(type + " requires message array");
    for (const auto& message : data[key]) {
      if (!message.is_object()) failMalformed(type + " requires message objects");
      assertV2MessageSource(message);
    }
  }
}

// 目标 v3 事件准入（等价原版 assertV3Event 的关键结构规则）
void assertV3Event(const Json& ev) {
  const std::string type = requireString(ev, "type", "format v3 event");
  const int64_t seq = requireCount(ev, "seq", "format v3 event");
  requireSafeInteger(ev, "time", "format v3 " + eventLabel(ev));
  if (ev.contains("ignorable") && ev["ignorable"] != true) failMalformed("ignorable must be true when present");
  const bool surface = isV3SurfaceType(type);
  const bool known = type == "feedback/message-put" || type == "feedback/message-delete" || type == "tool/ptc-dispatch" ||
                     type == "tool/ptc-dispatch-start" || isReleasedV2EventType(type);
  if (surface || !known) {
    checkExactKeys(ev, {"type", "seq", "time", "data"}, {"ignorable", "surfaceOp", "sourceEventSeqs"}, "format v3 " + eventLabel(ev));
  } else {
    checkExactKeys(ev, {"type", "seq", "time", "data"}, {"ignorable"}, "format v3 " + eventLabel(ev));
  }
  if (surface) {
    if (!ev.contains("surfaceOp")) failMalformed(type + " requires a surfaceOp marker");
    const Json& op = ev["surfaceOp"];
    if (!(op.is_string() && op == "append")) {
      checkExactKeys(op, {"op", "startSeq", "endSeq"}, {}, "format v3 " + eventLabel(ev) + " surfaceOp");
      if (op["op"] != "replace") failMalformed("format v3 " + eventLabel(ev) + " requires exact replace fields op/startSeq/endSeq");
      const auto start = asCount(op["startSeq"]);
      const auto end = asCount(op["endSeq"]);
      if (!start || !end || *start >= seq || *end >= seq) {
        failMalformed("format v3 " + eventLabel(ev) + " replacement endpoints must reference earlier events");
      }
    }
    if (type == "assistant/message" && ev.contains("sourceEventSeqs")) {
      failMalformed("assistant/message " + std::to_string(seq) + " embeds its stream and cannot carry sourceEventSeqs");
    }
    if (ev.contains("sourceEventSeqs")) {
      const Json& sources = ev["sourceEventSeqs"];
      if (!sources.is_array() || sources.empty()) failMalformed("format v3 " + eventLabel(ev) + " sourceEventSeqs must be a non-empty array");
      std::set<int64_t> seen;
      for (const auto& source : sources) {
        const auto n = asCount(source);
        if (!n || *n >= seq || !seen.insert(*n).second) {
          failMalformed("format v3 " + eventLabel(ev) + " sourceEventSeqs must be unique earlier seqs");
        }
      }
    }
  }
  const Json& data = ev.at("data");
  if (type == "request/header") {
    if (!data.is_object() || !data.contains("header") || !data["header"].is_object()) failMalformed("request/header header must be an object");
    if (data["header"].contains("system")) failUnsupported("format v3 request/header rejects retired header.system");
  } else if (type == "system/message") {
    if (!data.is_object()) failMalformed("system/message data must be an object");
    checkExactKeys(data, {"turn", "step", "message"}, {}, "system/message data");
    if (requireCount(data, "turn", "system/message data") == 0 || requireCount(data, "step", "system/message data") == 0) {
      failMalformed("system/message turn and step must be positive");
    }
    if (!data["message"].is_object()) failMalformed("system message must be an object");
    const Json& message = data["message"];
    checkExactKeys(message, {"id", "role", "source", "content"}, {}, "system message");
    if (!message["id"].is_string() || message["id"].get_ref<const std::string&>().empty() || message["role"] != "system") {
      failMalformed("system message requires an id and system role");
    }
    if (!message["source"].is_object() || message["source"].value("kind", std::string{}) != "plugin" ||
        !message["source"].contains("plugin") || !message["source"]["plugin"].is_string() ||
        message["source"]["plugin"].get_ref<const std::string&>().empty()) {
      failMalformed("system message requires plugin source");
    }
  } else if (type == "tool/result" && data.is_object() && data.contains("error")) {
    const auto msg = data.find("message");
    if (msg == data.end() || !msg->is_object() || !msg->contains("content") || !(*msg)["content"].is_array() ||
        (*msg)["content"].size() != 1 || !(*msg)["content"][0].is_object() || (*msg)["content"][0].value("type", std::string{}) != "tool-result" ||
        !(*msg)["content"][0].contains("isError") || (*msg)["content"][0]["isError"] != true) {
      failMalformed("format v3 " + eventLabel(ev) + " carries error metadata for a non-error tool result");
    }
  }
}

// v2 的 start/end 替换端点归一为 v3 的 startSeq/endSeq，并删除空的可选 header 字段
Json canonicalizeTransformedEvent(Json ev) {
  const std::string type = ev.at("type").get<std::string>();
  if (ev.contains("surfaceOp") && ev["surfaceOp"].is_object()) {
    const Json& replace = ev["surfaceOp"];
    checkExactKeys(replace, {"op", "start", "end"}, {}, "format v2 " + eventLabel(ev) + " surfaceOp");
    if (replace["op"] != "replace") failMalformed("format v2 " + eventLabel(ev) + " surfaceOp must replace");
    ev["surfaceOp"] = Json{{"op", "replace"},
                           {"startSeq", requireCount(replace, "start", "format v2 " + eventLabel(ev) + " surfaceOp")},
                           {"endSeq", requireCount(replace, "end", "format v2 " + eventLabel(ev) + " surfaceOp")}};
  }
  if (type == "request/header") {
    Json& data = ev["data"];
    if (!data.contains("header") || !data["header"].is_object()) failMalformed("format v2 request/header header must be an object");
    Json& header = data["header"];
    if (header.contains("tools") && header["tools"].is_array() && header["tools"].empty()) header.erase("tools");
    if (header.contains("adapterDefaults") && header["adapterDefaults"].is_object() && header["adapterDefaults"].empty()) {
      header.erase("adapterDefaults");
    }
  }
  assertV3Event(ev);
  return ev;
}

Json renamePtcEvent(Json ev) {
  const std::string type = ev.at("type").get<std::string>();
  if (type == "agent-preset/selected") {
    if (ev["data"].contains("agentPreset") && ev["data"]["agentPreset"] == "code") ev["data"]["agentPreset"] = "ptc";
    return ev;
  }
  if (type == "tool/code-dispatch-start") {
    ev["type"] = "tool/ptc-dispatch-start";
    return ev;
  }
  if (type == "tool/code-dispatch") {
    ev["type"] = "tool/ptc-dispatch";
    return ev;
  }
  auto rename_source = [](Json& message) {
    if (!message.is_object() || !message.contains("source") || !message["source"].is_object()) return;
    Json& source = message["source"];
    if (source.contains("kind") && source["kind"] == "plugin" && source.contains("plugin") && source["plugin"] == "tools-code-mode") {
      source["plugin"] = "tools-ptc";
    }
  };
  if (type == "user/message") {
    rename_source(ev["data"]);
  } else if (type == "agent/inbox/spliced" || type == "session/title-llm-request") {
    Json& data = ev["data"];
    const char* key = type == "agent/inbox/spliced" ? "inserted" : "messages";
    if (data.contains(key) && data[key].is_array()) {
      for (auto& message : data[key]) rename_source(message);
    }
  }
  return ev;
}

// v2 本地引用重映射：sourceEventSeq(s)、shadowedRange/Seqs、messageSeqs、sourceEventSeqs、surfaceOp 的 start/end
Json remapEvent(const Json& event, int64_t target_seq, const std::vector<int64_t>& mapping) {
  const int64_t source_seq = requireCount(event, "seq", "format v2 event");
  auto one = [&](const Json& value) -> int64_t {
    const auto source = asCount(value);
    if (!source || *source >= source_seq || static_cast<size_t>(*source) >= mapping.size() ||
        mapping[static_cast<size_t>(*source)] < 0) {
      failMalformed("reference must name an earlier source event");
    }
    return mapping[static_cast<size_t>(*source)];
  };
  auto list = [&](const Json& value) -> Json {
    if (!value.is_array()) failMalformed("sequence references must be an array");
    Json out = Json::array();
    for (const auto& item : value) out.push_back(one(item));
    return out;
  };
  Json out = event;
  out["seq"] = target_seq;
  Json& data = out["data"];
  const std::string type = event.at("type").get<std::string>();
  if (type == "command/done") {
    if (data.contains("sourceEventSeq")) data["sourceEventSeq"] = one(data["sourceEventSeq"]);
  } else if (type == "compaction/summary" || type == "compaction/prune") {
    if (!data.contains("shadowedRange") || !data["shadowedRange"].is_object()) failMalformed("sequence range must be an object");
    Json range = data["shadowedRange"];
    range["start"] = one(range["start"]);
    range["end"] = one(range["end"]);
    data["shadowedRange"] = std::move(range);
    data["shadowedSeqs"] = list(data["shadowedSeqs"]);
  } else if (type == "session/title" || type == "session/title-llm-request") {
    data["messageSeqs"] = list(data["messageSeqs"]);
  }
  if (event.contains("sourceEventSeqs")) out["sourceEventSeqs"] = list(event["sourceEventSeqs"]);
  if (event.contains("surfaceOp") && event["surfaceOp"].is_object()) {
    const Json& replace = event["surfaceOp"];
    out["surfaceOp"] = Json{{"op", "replace"}, {"start", one(replace["start"])}, {"end", one(replace["end"])}};
  }
  return out;
}

}  // namespace

class V2ToV3Stage {
 public:
  V2ToV3Stage(const Json& header, std::optional<uint64_t> input_source_cut)
      : header_(header), input_source_cut_(input_source_cut) {
    is_seeded_ = header.at("isSeeded").get<bool>();
    if (is_seeded_) {
      source_cut_ = std::nullopt;
      target_cut_ = std::nullopt;
    } else {
      source_cut_ = uint64_t{0};
      target_cut_ = uint64_t{0};
    }
  }

  void transformEvent(const Json& event, std::vector<Json>& out);
  uint64_t finish();

 private:
  void observeMessageIds(const Json& event);
  void emitSystem(const std::string& prompt, const Json& anchor, std::vector<Json>& out);

  const Json& header_;
  std::optional<uint64_t> input_source_cut_;
  bool is_seeded_ = false;
  std::vector<int64_t> mapping_;
  std::set<std::string> original_ids_;
  std::set<std::string> generated_ids_;
  int64_t target_seq_ = 0;
  std::optional<uint64_t> source_cut_;
  std::optional<int64_t> target_cut_;
  std::optional<uint64_t> last_foreign_delivery_seq_;
  struct Step {
    int64_t turn = 0;
    int64_t step = 0;
  };
  std::optional<Step> step_;
  std::optional<int64_t> head_;
  std::string prompt_;
};

void V2ToV3Stage::observeMessageIds(const Json& event) {
  const std::string type = event.at("type").get<std::string>();
  const Json& data = event.at("data");
  std::vector<const Json*> messages;
  if (type == "user/message") messages.push_back(&data);
  else if (type == "assistant/message" || type == "tool/result") {
    if (data.contains("message") && data["message"].is_object()) messages.push_back(&data["message"]);
  } else if (type == "agent/inbox/spliced" || type == "session/title-llm-request") {
    const char* key = type == "agent/inbox/spliced" ? "inserted" : "messages";
    if (data.contains(key) && data[key].is_array()) {
      for (const auto& message : data[key]) {
        if (message.is_object()) messages.push_back(&message);
      }
    }
  }
  for (const Json* message : messages) {
    if (!message->contains("id") || !(*message)["id"].is_string()) continue;
    const std::string id = (*message)["id"].get<std::string>();
    if (generated_ids_.count(id) > 0) failUnsupported("source message id collides with a generated system message id");
    original_ids_.insert(id);
  }
}

void V2ToV3Stage::emitSystem(const std::string& prompt, const Json& anchor, std::vector<Json>& out) {
  if (!step_.has_value()) {
    failUnsupported("format v2 changed request prompt outside an open step cannot retain source chronology");
  }
  const Json identity = Json::array({"session-format-v2-to-v3", header_.at("id"), anchor.at("seq"), anchor.at("type")});
  const std::string id = "v2-to-v3-system-" + crypto::sha256Hex(identity.dump());
  if (original_ids_.count(id) > 0 || generated_ids_.count(id) > 0) {
    failUnsupported("generated system message id collides with an existing message id");
  }
  generated_ids_.insert(id);
  const int64_t seq = target_seq_++;
  Json content = prompt.empty() ? Json::array() : Json::array({{{"type", "text"}, {"text", prompt}}});
  Json message = {{"id", id}, {"role", "system"}, {"source", {{"kind", "plugin"}, {"plugin", "@deepseek-ai/dsh-system-prompt"}}}, {"content", std::move(content)}};
  Json ev = {{"type", "system/message"},
             {"seq", seq},
             {"time", anchor.at("time")},
             {"data", {{"turn", step_->turn}, {"step", step_->step}, {"message", std::move(message)}}}};
  if (!head_.has_value()) {
    ev["surfaceOp"] = "append";
  } else {
    ev["surfaceOp"] = Json{{"op", "replace"}, {"start", *head_}, {"end", *head_}};
    ev["sourceEventSeqs"] = Json::array({*head_});
  }
  head_ = seq;
  prompt_ = prompt;
  out.push_back(canonicalizeTransformedEvent(std::move(ev)));
}

void V2ToV3Stage::transformEvent(const Json& event, std::vector<Json>& out) {
  const int64_t seq = requireCount(event, "seq", "format v2 event");
  if (static_cast<size_t>(seq) != mapping_.size()) failMalformed("format v2 source events must be dense");
  assertV2Event(event);
  observeMessageIds(event);
  const std::string type = event.at("type").get<std::string>();
  const Json& data = event.at("data");
  Json source = event;
  if (type == "request/header") {
    const Json& header = data.at("header");
    std::string prompt;
    if (header.contains("system") && header["system"].is_string()) prompt = header["system"].get<std::string>();
    if (prompt != prompt_) emitSystem(prompt, event, out);
    Json& source_data = source["data"];
    source_data["header"].erase("system");
  }
  if (isV3SurfaceType(type) && !head_.has_value()) {
    failUnsupported("format v2 surface before first step cannot acquire a system head without changing chronology");
  }
  if (type == "session/end-seed" && data.contains("inherited") && data["inherited"] == true) {
    if (!is_seeded_) failMalformed("format v2 unseeded Session contains an inherited end-seed marker");
    source_cut_ = static_cast<uint64_t>(seq);
    target_cut_ = target_seq_;
  }
  if (type == "session-log-deepseek/delivery-accepted") {
    if (data.contains("sessionFormatVersion") && asSafeInteger(data["sessionFormatVersion"]) == std::optional<int64_t>(3)) {
      failMalformed("format v2 delivery marker claims target format v3");
    }
    if (data.contains("sessionFormatVersion") && asSafeInteger(data["sessionFormatVersion"]) == std::optional<int64_t>(2) &&
        (!data.contains("sessionId") || data["sessionId"] != header_.at("id"))) {
      last_foreign_delivery_seq_ = static_cast<uint64_t>(seq);
    }
  }
  Json target = remapEvent(source, target_seq_, mapping_);
  mapping_.push_back(target_seq_++);
  out.push_back(canonicalizeTransformedEvent(renamePtcEvent(std::move(target))));
  if (type == "step/start") {
    step_ = Step{requireCount(data, "turn", "step/start data"), requireCount(data, "step", "step/start data")};
    if (!head_.has_value()) emitSystem("", event, out);
  } else if (type == "step/end" || type == "turn/end") {
    step_.reset();
  }
}

uint64_t V2ToV3Stage::finish() {
  if (!source_cut_.has_value()) failMalformed("format v2 inherited end-seed marker is missing");
  if (!target_cut_.has_value()) failMalformed("format v2 target inherited cut is unknown");
  if (input_source_cut_.has_value() && *input_source_cut_ != *source_cut_) {
    failMalformed("format v2 inherited end-seed marker disagrees with its source cut");
  }
  if (last_foreign_delivery_seq_.has_value() &&
      (!header_.contains("parentSession") || *last_foreign_delivery_seq_ >= *source_cut_)) {
    failMalformed("current-generation delivery marker names the wrong Session");
  }
  return static_cast<uint64_t>(*target_cut_);
}

std::vector<Json> migrateV2ToV3Stage(const Json& header, std::optional<uint64_t> source_inherited,
                                     std::vector<Json> events, uint64_t& out_inherited) {
  if (asSafeInteger(header.value("version", Json())) != std::optional<int64_t>(2)) failMalformed("expected format v2 header");
  checkExactKeys(header, {"version", "id", "createdAt", "isSeeded", "delegationDepth"},
                 {"cwd", "parentSession", "origin", "agentPreset"}, "format v2 header");
  if (!header.contains("id") || !header["id"].is_string()) failMalformed("format v2 header id must be a string");
  (void)requireCount(header, "createdAt", "format v2 header");
  (void)requireCount(header, "delegationDepth", "format v2 header");
  if (!header.contains("isSeeded") || !header["isSeeded"].is_boolean()) failMalformed("format v2 header isSeeded must be boolean");
  if (header.contains("origin") && header["origin"] != "subagent") failMalformed("format v2 header origin must be \"subagent\"");
  V2ToV3Stage stage(header, source_inherited);
  std::vector<Json> out;
  out.reserve(events.size() + 8);
  for (const auto& ev : events) stage.transformEvent(ev, out);
  out_inherited = stage.finish();
  return out;
}

}  // namespace dsh::compat::migration_detail
