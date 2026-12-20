#include "compat/session_migration_internal.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>

namespace dsh::compat::migration_detail {

namespace {

const std::set<std::string_view>& v3EventTypes() {
  static const std::set<std::string_view> kTypes = {
      "agent-preset/selected", "agent/inbox/spliced", "approval/asked", "approval/decided", "approval/policy",
      "assistant/attempt", "assistant/message", "command/done", "command/run", "compaction/end", "compaction/prune",
      "compaction/start", "compaction/summary", "deliverables/presented", "feedback/message-delete",
      "feedback/message-put", "feedback/record", "goal/change", "hook/invoked", "hook/result", "image/offload",
      "llm/retry", "llm/retry-started", "model/selection", "permission/preset", "plan/mode", "request/context",
      "request/header", "sandbox/mode", "schedule/change", "session-log-deepseek/delivery-accepted",
      "session/end-seed", "session/title", "session/title-llm-request", "step/end", "step/start", "subagent/catalog",
      "subagent/descriptor", "subagent/model-selection-policy", "system/message", "team/member",
      "team/message/delivered", "team/message/queued", "team/task", "todo/write", "tool-workflow/agent-end",
      "tool-workflow/agent-start", "tool-workflow/run-end", "tool-workflow/run-start", "tool/call",
      "tool/ptc-dispatch", "tool/ptc-dispatch-start", "tool/result", "turn/end", "turn/start", "user/message",
      "web/deepseek-search-llm-request", "workspace/changes"};
  return kTypes;
}

bool isV3SurfaceType(std::string_view type) {
  return type == "system/message" || type == "user/message" || type == "assistant/message" || type == "tool/result";
}

// v3 源事件信封校验：v3 的 surfaceOp 用 startSeq/endSeq（v2 的 start/end 已在 v2→v3 归一）
void assertV3Envelope(const Json& ev, const std::string& type, uint64_t seq) {
  const bool surface = isV3SurfaceType(type);
  const bool known = surface || v3EventTypes().count(type) > 0;
  if (surface || !known) {
    checkExactKeys(ev, {"type", "seq", "time", "data"}, {"ignorable", "surfaceOp", "sourceEventSeqs"}, "format v3 " + eventLabel(ev));
  } else {
    checkExactKeys(ev, {"type", "seq", "time", "data"}, {"ignorable"}, "format v3 " + eventLabel(ev));
  }
  requireSafeInteger(ev, "time", "format v3 " + eventLabel(ev));
  if (ev.contains("ignorable") && ev["ignorable"] != true) failMalformed("format v3 " + eventLabel(ev) + " ignorable must be true when present");
  if (!surface) return;
  if (!ev.contains("surfaceOp")) failMalformed("format v3 " + eventLabel(ev) + " requires a surfaceOp marker");
  const Json& op = ev["surfaceOp"];
  if (!(op.is_string() && op == "append")) {
    checkExactKeys(op, {"op", "startSeq", "endSeq"}, {}, "format v3 " + eventLabel(ev) + " surfaceOp");
    if (op["op"] != "replace") failMalformed("format v3 " + eventLabel(ev) + " requires exact replace fields op/startSeq/endSeq");
    const auto start = asCount(op["startSeq"]);
    const auto end = asCount(op["endSeq"]);
    if (!start || !end || static_cast<uint64_t>(*start) >= seq || static_cast<uint64_t>(*end) >= seq) {
      failMalformed("format v3 " + eventLabel(ev) + " replacement endpoints must reference earlier events");
    }
  }
  if (type == "assistant/message" && ev.contains("sourceEventSeqs")) {
    failMalformed("format v3 " + eventLabel(ev) + " embeds its stream and cannot carry sourceEventSeqs");
  }
  if (ev.contains("sourceEventSeqs")) {
    const Json& sources = ev["sourceEventSeqs"];
    if (!sources.is_array() || sources.empty()) failMalformed("format v3 " + eventLabel(ev) + " sourceEventSeqs must be a non-empty array");
    std::set<int64_t> seen;
    for (const auto& source : sources) {
      const auto n = asCount(source);
      if (!n || static_cast<uint64_t>(*n) >= seq || !seen.insert(*n).second) {
        failMalformed("format v3 " + eventLabel(ev) + " sourceEventSeqs must be unique earlier seqs");
      }
    }
  }
}

const std::set<std::string_view>& sameNameProducers() {
  static const std::set<std::string_view> kProducers = {
      "agent-instructions", "session-reference", "team-message", "goal", "skill-invocation", "skill-catalog",
      "coordinator", "subagent-report", "subagent-settled", "webhook", "agent-message", "model-selection",
      "plan-mode", "time-context", "tmux-context", "user-approval", "repeat-tool-reminder", "tool-cordis",
      "cordis-host-runner", "tool-goal", "tool-jobs", "hooks-codex", "hooks-claude-code", "schedule",
      "dsh-session-title-llm"};
  return kProducers;
}

std::string producerKind(const std::string& plugin, const std::optional<std::string>& role) {
  if (plugin == "@deepseek-ai/dsh-system-prompt" && role && *role == "system") return "system-prompt";
  if (plugin == "compact") return "compact-checkpoint";
  if (plugin == "tools-code-mode" || plugin == "tools-ptc") return "ptc-mode";
  if (plugin == "dsh-compaction-basic") return "compact-basic";
  if (plugin == "@deepseek-ai/dsh-system-prompt") return "runtime-context";
  if (sameNameProducers().count(plugin) > 0) return plugin;
  return "plugin:" + plugin;
}

// v3 插件式 source.kind="plugin" → v4 生产者自有的 kind；其余直接 kind 原样保留
Json rewriteV3MessageSource(const Json& source, uint64_t seq, const std::optional<std::string>& role) {
  const auto kind = source.contains("kind") ? asString(source["kind"]) : std::nullopt;
  if (!kind || kind->empty()) failMalformed("message source at seq " + std::to_string(seq) + " requires a nonempty kind");
  if (*kind != "plugin") return source;
  const auto plugin = source.contains("plugin") ? asString(source["plugin"]) : std::nullopt;
  if (!plugin) failMalformed("plugin source at seq " + std::to_string(seq) + " is not canonical: plugin requires a string");
  const std::string kind2 = producerKind(*plugin, role);
  Json out = Json::object();
  for (auto it = source.begin(); it != source.end(); ++it) {
    if (it.key() == "plugin") continue;
    if (it.key() == "kind") out["kind"] = kind2;
    else out[it.key()] = it.value();
  }
  return out;
}

template <typename Fn>
Json mapEventMessages(const Json& ev, Fn&& transform) {
  const std::string type = ev.at("type").get<std::string>();
  Json out = ev;
  if (!out.contains("data") || !out["data"].is_object()) {
    if (type == "user/message" || type == "developer/message" || type == "system/message" || type == "assistant/message" ||
        type == "tool/result" || type == "agent/inbox/spliced" || type == "session/title-llm-request") {
      failMalformed(type + " requires a message object");
    }
    return out;
  }
  Json& data = out["data"];
  if (type == "user/message") {
    out["data"] = transform(std::move(data));
  } else if (type == "developer/message" || type == "system/message" || type == "assistant/message" || type == "tool/result") {
    if (!data.contains("message") || !data["message"].is_object()) failMalformed(type + " requires a message");
    data["message"] = transform(std::move(data["message"]));
  } else if (type == "agent/inbox/spliced" || type == "session/title-llm-request") {
    const char* key = type == "agent/inbox/spliced" ? "inserted" : "messages";
    if (!data.contains(key) || !data[key].is_array()) failMalformed(type + " requires message array");
    for (auto& message : data[key]) {
      if (!message.is_object()) failMalformed(type + " requires message objects");
      message = transform(std::move(message));
    }
  }
  return out;
}

bool inSet(std::initializer_list<std::string_view> values, std::string_view value) {
  for (const auto v : values) {
    if (v == value) return true;
  }
  return false;
}

Json extensionFields(const Json& value, std::initializer_list<std::string_view> fields, const char* owner) {
  Json out = Json::object();
  for (auto it = value.begin(); it != value.end(); ++it) {
    if (inSet(fields, it.key())) continue;
    out[std::string("plugin:") + owner + ":" + it.key()] = it.value();
  }
  return out;
}

// tool/result：把 v3 的 user 消息 + 单个 tool-result 包装块提升为 v4 原生 tool-role 消息
Json liftToolResult(Json ev) {
  const std::string type = ev.at("type").get<std::string>();
  if (type != "tool/result") return ev;
  if (!ev.contains("data") || !ev["data"].is_object()) return ev;
  Json& data = ev["data"];
  if (!data.contains("message") || !data["message"].is_object()) return ev;
  Json& message = data["message"];
  if (!message.contains("role") || message["role"] != "user") return ev;
  const uint64_t seq = static_cast<uint64_t>(requireCount(ev, "seq", "format v3 tool/result"));
  const std::string subject = "format v3 tool/result at seq " + std::to_string(seq);
  const auto id = message.contains("id") ? asString(message["id"]) : std::nullopt;
  const Json* source = message.contains("source") && message["source"].is_object() ? &message["source"] : nullptr;
  const auto call_id = source && source->contains("callId") ? asString((*source)["callId"]) : std::nullopt;
  const Json* wrapper = nullptr;
  if (message.contains("content") && message["content"].is_array() && message["content"].size() == 1 && message["content"][0].is_object()) {
    wrapper = &message["content"][0];
  }
  if (!id || id->empty() || !source || !source->contains("kind") || (*source)["kind"] != "tool" || !call_id || call_id->empty() ||
      !wrapper || !wrapper->contains("type") || (*wrapper)["type"] != "tool-result" || !wrapper->contains("toolCallId") ||
      (*wrapper)["toolCallId"] != *call_id) {
    failMalformed(subject + " requires exactly one tool-result wrapper matching its tool source");
  }
  if (wrapper->contains("isError") && !(*wrapper)["isError"].is_boolean()) failMalformed(subject + " tool-result isError must be boolean");
  if (!wrapper->contains("content")) failMalformed(subject + " tool-result content must be an array");
  const Json& content = (*wrapper)["content"];
  if (!content.is_array()) failMalformed(subject + " tool-result content must be an array");
  for (const auto& block : content) {
    if (block.is_object() && block.contains("type") && block["type"] == "tool-result") {
      failUnsupported(subject + " contains a nested tool-result unsupported by this converter");
    }
  }
  Json target = Json::object();
  target["role"] = "tool";
  target["source"] = *source;
  target["toolCallId"] = *call_id;
  target["content"] = content;
  if (wrapper->contains("isError")) target["isError"] = (*wrapper)["isError"];
  target["id"] = *id;
  const Json message_ext = extensionFields(message, {"id", "role", "source", "content"}, "message");
  const Json result_ext = extensionFields(*wrapper, {"type", "toolCallId", "content", "isError"}, "result");
  for (auto it = message_ext.begin(); it != message_ext.end(); ++it) target[it.key()] = it.value();
  for (auto it = result_ext.begin(); it != result_ext.end(); ++it) target[it.key()] = it.value();
  data["message"] = std::move(target);
  return ev;
}

bool isV3BlockType(std::string_view type) {
  return type == "text" || type == "reasoning" || type == "image" || type == "file" || type == "tool-call" || type == "tool-result";
}

Json migrateV3Block(const Json& value, const std::string& subject) {
  if (!value.is_object() || !value.contains("type") || !value["type"].is_string()) {
    failMalformed(subject + " requires content blocks with string type tags");
  }
  const std::string type = value["type"].get<std::string>();
  if (isV3BlockType(type)) return value;
  Json out = value;
  out["type"] = "plugin:" + type;
  return out;
}

Json migrateV3Content(const Json& content, const std::string& subject) {
  if (!content.is_array()) failMalformed(subject + " content must be an array");
  Json out = Json::array();
  for (size_t i = 0; i < content.size(); ++i) {
    out.push_back(migrateV3Block(content[i], subject + "[" + std::to_string(i) + "]"));
  }
  return out;
}

Json migrateV3Message(const Json& message, const std::string& subject) {
  if (!message.is_object()) failMalformed(subject + " message must be an object");
  if (!message.contains("content")) failMalformed(subject + " content must be an array");
  Json out = message;
  out["content"] = migrateV3Content(message["content"], subject);
  return out;
}

// 未列入 v3 基础内容标签的 type 统一命名空间化为 plugin:<旧 type>；stream 的 block-start/block-end 同理
Json migrateV3Chunk(const Json& chunk, const std::string& subject) {
  if (!chunk.is_object()) return chunk;
  const auto type = chunk.contains("type") ? asString(chunk["type"]) : std::nullopt;
  if (type && *type == "block-end") {
    if (!chunk.contains("block")) failMalformed(subject + ".block requires a content block");
    Json out = chunk;
    out["block"] = migrateV3Block(chunk["block"], subject + ".block");
    return out;
  }
  if (type && *type == "block-start") {
    if (!chunk.contains("blockType") || !chunk["blockType"].is_string()) failMalformed(subject + " blockType must be a string");
    const std::string original = chunk["blockType"].get<std::string>();
    if (isV3BlockType(original)) return chunk;
    Json out = chunk;
    out["blockType"] = "plugin:" + original;
    return out;
  }
  return chunk;
}

Json migrateV3EventContent(const Json& ev) {
  const uint64_t seq = static_cast<uint64_t>(requireCount(ev, "seq", "format v3 event"));
  const std::string type = ev.at("type").get<std::string>();
  const std::string subject = "format v3 " + eventLabel(ev);
  Json mapped = mapEventMessages(ev, [&](Json message) { return migrateV3Message(message, subject); });
  if (!mapped.contains("data") || !mapped["data"].is_object()) return mapped;
  Json& data = mapped["data"];
  auto content_field = [&](const char* key) {
    if (!data.contains(key)) failMalformed(subject + "." + key + " content must be an array");
    data[key] = migrateV3Content(data[key], subject + "." + key);
  };
  if (type == "compaction/summary") {
    content_field("summary");
    if (data.contains("rawOutput")) content_field("rawOutput");
  } else if (type == "tool/ptc-dispatch") {
    content_field("content");
  } else if (type == "team/message/queued" && data.contains("message") && data["message"].is_object()) {
    data["message"] = migrateV3Message(data["message"], subject);
  }
  if (type == "request/header" && data.contains("header") && data["header"].is_object()) {
    Json& header = data["header"];
    if (header.contains("tools") && header["tools"].is_array()) {
      for (size_t i = 0; i < header["tools"].size(); ++i) {
        const Json& tool = header["tools"][i];
        if (tool.is_object() && tool.contains("deferLoading")) {
          failUnsupported(subject + ".header.tools[" + std::to_string(i) + "] contains deferLoading, which is only defined in V4");
        }
      }
    }
  }
  if ((type == "assistant/message" || type == "assistant/attempt") && data.contains("stream") && data["stream"].is_array()) {
    for (size_t i = 0; i < data["stream"].size(); ++i) {
      Json& entry = data["stream"][i];
      if (!entry.is_object() || !entry.contains("type") || entry["type"] != "chunk") continue;
      if (!entry.contains("chunk")) failMalformed(subject + ".stream[" + std::to_string(i) + "].chunk must be an object");
      entry["chunk"] = migrateV3Chunk(entry["chunk"], subject + ".stream[" + std::to_string(i) + "].chunk");
    }
  }
  (void)seq;
  return mapped;
}

// 仅在插入过 interrupted turn/end 使坐标偏移时重映射 v3 的本地同源引用（含 surfaceOp 的 startSeq/endSeq）
Json remapV3References(const Json& event, uint64_t seq, const std::vector<int64_t>& mapping) {
  const uint64_t source_seq = static_cast<uint64_t>(requireCount(event, "seq", "format v3 event"));
  if (seq == source_seq) return event;
  auto reference = [&](const Json& value) -> int64_t {
    const auto source = asCount(value);
    if (!source || static_cast<uint64_t>(*source) >= source_seq || static_cast<uint64_t>(*source) >= mapping.size() ||
        mapping[static_cast<size_t>(*source)] < 0) {
      failMalformed("V3 reference must name an earlier source event");
    }
    return mapping[static_cast<size_t>(*source)];
  };
  auto references = [&](const Json& value) -> Json {
    if (!value.is_array()) failMalformed("V3 event references must be an array");
    Json out = Json::array();
    for (const auto& item : value) out.push_back(reference(item));
    return out;
  };
  Json out = event;
  out["seq"] = static_cast<int64_t>(seq);
  Json& data = out["data"];
  const std::string type = event.at("type").get<std::string>();
  if (type == "command/done") {
    if (data.contains("sourceEventSeq")) data["sourceEventSeq"] = reference(data["sourceEventSeq"]);
  } else if (type == "compaction/summary" || type == "compaction/prune") {
    if (!data.contains("shadowedRange") || !data["shadowedRange"].is_object()) failMalformed("V3 event reference container must be an object");
    Json& range = data["shadowedRange"];
    range["start"] = reference(range["start"]);
    range["end"] = reference(range["end"]);
    data["shadowedSeqs"] = references(data["shadowedSeqs"]);
  } else if (type == "session/title" || type == "session/title-llm-request") {
    data["messageSeqs"] = references(data["messageSeqs"]);
  } else if (type == "image/offload") {
    if (!data.contains("targets") || !data["targets"].is_array()) failMalformed("V3 image offload targets must be an array");
    for (auto& target : data["targets"]) {
      if (!target.is_object()) failMalformed("V3 event reference container must be an object");
      target["seq"] = reference(target["seq"]);
    }
  }
  if (out.contains("sourceEventSeqs")) out["sourceEventSeqs"] = references(out["sourceEventSeqs"]);
  const auto op = out.find("surfaceOp");
  if (op != out.end() && op->is_object()) {
    (*op)["startSeq"] = reference((*op)["startSeq"]);
    (*op)["endSeq"] = reference((*op)["endSeq"]);
  }
  return out;
}

Json catalogFact(const Json& value) {
  const std::string subject = "subagent/catalog";
  if (!value.is_object()) failMalformed(subject + " requires a supported versioned catalog fact");
  const auto version = value.contains("version") ? asSafeInteger(value["version"]) : std::nullopt;
  const auto mode = value.contains("mode") ? asString(value["mode"]) : std::nullopt;
  if (!version || (*version != 0 && *version != 1 && *version != 2)) failMalformed(subject + " requires a supported versioned catalog fact");
  if (!value.contains("childId") || !value["childId"].is_string()) failMalformed(subject + " requires a supported versioned catalog fact");
  if (!mode || (*mode != "continuable" && *mode != "one-shot" && *mode != "external" && *mode != "unknown")) {
    failMalformed(subject + " requires a supported versioned catalog fact");
  }
  if ((*version == 2) != (*mode == "external")) failMalformed(subject + " requires a supported versioned catalog fact");
  if (*version == 0 && *mode == "unknown") failMalformed(subject + " requires a supported versioned catalog fact");
  if (*mode == "continuable" && (!value.contains("label") || !value["label"].is_string())) {
    failMalformed(subject + " requires a supported versioned catalog fact");
  }
  if (value.contains("label") && !value["label"].is_string()) failMalformed(subject + " requires a supported versioned catalog fact");
  (void)requireCount(value, "childCreatedAt", subject);
  return value;
}

}  // namespace

// 原版 facts.ts childCatalogSource：只校验外部子会话证据的形状（不解释 descriptor）
void validateChildCatalogSource(const Json& source) {
  if (!source.is_object() || !source.contains("childId") || !source["childId"].is_string() ||
      !source.contains("descriptor")) {
    failUnsupported("catalog migration requires historical child identity and descriptor evidence");
  }
  (void)requireCount(source, "childCreatedAt", "catalog child creation time");
  (void)requireCount(source, "descriptorCount", "child descriptor count");
}

namespace {

std::string childCatalogSubject(const Json& source) {
  std::string subject = "Session " + source["childId"].get<std::string>();
  if (source.contains("sourcePath") && source["sourcePath"].is_string()) {
    subject += " (raw log: " + source["sourcePath"].get<std::string>() + ")";
  }
  return subject;
}

}  // namespace

// 原版 facts.ts childCatalogFact：仅当子会话在继承截点之后恰有一个已知版本的描述符时才产出 catalog fact；
// 否则返回 nullopt，调用方落为 mode:"unknown" 的版本 1 条目（身份保留、能力未知）。
std::optional<Json> childCatalogFact(const Json& source) {
  const std::string id = source["childId"].get<std::string>();
  const Json& descriptor = source["descriptor"];
  const int64_t count = requireCount(source, "descriptorCount", "child descriptor count");
  const auto version = descriptor.is_object() && descriptor.contains("version")
                           ? asSafeInteger(descriptor["version"])
                           : std::nullopt;
  const bool known = version.has_value() && (*version == 1 || *version == 2 || *version == 3);
  if (count != 1 || !known) return std::nullopt;
  const std::string subject = childCatalogSubject(source);
  if (!descriptor.contains("provider") || !descriptor["provider"].is_string()) {
    failUnsupported(subject + " has an invalid subagent descriptor provider");
  }
  const std::string mode = descriptor.contains("mode") && descriptor["mode"].is_string()
                               ? descriptor["mode"].get<std::string>()
                               : std::string();
  // V1 描述符只描述可续跑子代理，没有 mode 字段
  if (*version != 1 && mode != "continuable" && mode != "one-shot") {
    failUnsupported(subject + " has an invalid subagent descriptor mode");
  }
  Json entry = {{"version", 0},
                {"childId", id},
                {"childCreatedAt", source["childCreatedAt"]},
                {"mode", *version == 1 ? std::string("continuable") : mode}};
  if (descriptor.contains("label")) entry["label"] = descriptor["label"];
  return catalogFact(entry);
}

class V3ToV4Stage {
 public:
  V3ToV4Stage(const Json& header, std::optional<uint64_t> input_source_cut, const std::vector<Json>& children)
      : header_(header), input_source_cut_(input_source_cut) {
    is_seeded_ = header_.at("isSeeded").get<bool>();
    if (is_seeded_) {
      cut_ = std::nullopt;
      source_cut_ = std::nullopt;
    } else {
      cut_ = uint64_t{0};
      source_cut_ = uint64_t{0};
    }
    header_id_ = header_.at("id").get<std::string>();
    time_ = requireCount(header_, "createdAt", "format v3 header");
    // 外部子会话证据：先校验形状，再按创建时间 + childId 稳定排序（原版构造函数同序）
    for (const auto& child : children) {
      validateChildCatalogSource(child);
      candidates_.push_back(child);
    }
    std::sort(candidates_.begin(), candidates_.end(), [](const Json& left, const Json& right) {
      const int64_t lc = left["childCreatedAt"].get<int64_t>();
      const int64_t rc = right["childCreatedAt"].get<int64_t>();
      if (lc != rc) return lc < rc;
      return left["childId"].get_ref<const std::string&>() < right["childId"].get_ref<const std::string&>();
    });
  }

  void transformEvent(const Json& event, std::vector<Json>& out);
  uint64_t finish(std::vector<Json>& out);

 private:
  std::optional<std::string> validateDeliveryAccepted(const Json& event);

  const Json& header_;
  std::optional<uint64_t> input_source_cut_;
  bool is_seeded_ = false;
  std::string header_id_;
  std::vector<Json> catalogs_;
  std::vector<Json> candidates_;
  std::optional<uint64_t> cut_;
  std::optional<uint64_t> source_cut_;
  std::vector<int64_t> mapping_;
  std::optional<int64_t> turn_;
  bool step_open_ = false;
  bool next_turn_spliced_ = false;
  int64_t next_seq_ = 0;
  int64_t time_ = 0;
  std::optional<uint64_t> foreign_delivery_seq_;
};

std::optional<std::string> V3ToV4Stage::validateDeliveryAccepted(const Json& event) {
  const std::string type = event.at("type").get<std::string>();
  if (type != "session-log-deepseek/delivery-accepted") return std::nullopt;
  const Json& data = event.at("data");
  if (!data.is_object()) failMalformed("delivery-accepted data must be an object");
  int64_t version = 0;
  if (data.contains("sessionFormatVersion")) version = requireCount(data, "sessionFormatVersion", "delivery-accepted data");
  if (version != 3) return std::nullopt;
  const int64_t through_seq = requireCount(data, "throughSeq", "delivery-accepted data");
  const int64_t marker_seq = requireCount(event, "seq", "delivery-accepted");
  if (through_seq >= marker_seq) failMalformed("delivery throughSeq must precede its marker");
  const auto id = data.contains("sessionId") ? asString(data["sessionId"]) : std::nullopt;
  if (!id || id->empty()) failMalformed("delivery requires a nonempty Session id");
  return id;
}

void V3ToV4Stage::transformEvent(const Json& event, std::vector<Json>& out) {
  const uint64_t seq = static_cast<uint64_t>(requireCount(event, "seq", "format v3 event"));
  if (seq != mapping_.size()) failMalformed("V3 source events must be dense");
  const std::string type = event.at("type").get<std::string>();
  const auto it_data = event.find("data");
  if (it_data == event.end() || !it_data->is_object()) failMalformed("format v3 " + eventLabel(event) + " data must be an object");
  const Json& data = *it_data;
  const int64_t event_time = requireSafeInteger(event, "time", "format v3 " + eventLabel(event));

  // 先观察（旧轮未闭合且刚发生 next-turn 注入）再更新轮/步状态
  std::optional<int64_t> interrupted;
  if (type == "turn/start" && turn_.has_value() && !step_open_ && next_turn_spliced_ && data.contains("turn") &&
      asSafeInteger(data["turn"]) == std::optional<int64_t>(*turn_ + 1)) {
    interrupted = *turn_;
  }
  next_turn_spliced_ = type == "agent/inbox/spliced" && data.contains("target") && data["target"] == "next-turn" &&
                        data.contains("inserted") && data["inserted"].is_array() && !data["inserted"].empty();
  if (type == "turn/start" && data.contains("turn") && asSafeInteger(data["turn"]).has_value()) {
    turn_ = asSafeInteger(data["turn"]);
  } else if (type == "turn/end") {
    turn_.reset();
  } else if (type == "step/start") {
    step_open_ = true;
  } else if (type == "step/end") {
    step_open_ = false;
  }
  if (interrupted.has_value()) {
    out.push_back(Json{{"type", "turn/end"},
                       {"seq", next_seq_++},
                       {"time", event_time},
                       {"data", {{"turn", *interrupted}, {"reason", {{"kind", "interrupted"}}}}}});
  }
  const int64_t target_seq = next_seq_++;
  time_ = event_time;

  if (type == "session/end-seed" && data.contains("inherited") && data["inherited"] == true) {
    if (!is_seeded_) failMalformed("unseeded format v3 Session contains an inherited end-seed marker");
    source_cut_ = seq;
    cut_ = static_cast<uint64_t>(target_seq);
    catalogs_.clear();
  } else if (type == "subagent/catalog") {
    catalogs_.push_back(data);
  }

  // delivery 标记代际检查：v3 标记不得声称 v4；当前代跨会话归属留给 finish 判定
  const std::optional<std::string> delivery_id = validateDeliveryAccepted(event);
  if (type == "session-log-deepseek/delivery-accepted") {
    if (data.contains("sessionFormatVersion") && asSafeInteger(data["sessionFormatVersion"]) == std::optional<int64_t>(4)) {
      failUnsupported("format v3 delivery marker claims target format v4");
    }
    if (delivery_id.has_value() && *delivery_id != header_id_) foreign_delivery_seq_ = seq;
  }

  // 未知 ignorable 事件：只做 plugin: 命名空间化与 seq 重编号，payload 与 surface 元数据保持不透明
  const bool ignorable = event.contains("ignorable") && event["ignorable"] == true;
  if (ignorable && v3EventTypes().count(type) == 0) {
    Json opaque = event;
    opaque["type"] = "plugin:" + type;
    mapping_.push_back(target_seq);
    opaque["seq"] = target_seq;
    out.push_back(std::move(opaque));
    return;
  }
  if (v3EventTypes().count(type) == 0) {
    failUnsupported("format v3 contains unknown event type \"" + type + "\" at seq " + std::to_string(seq));
  }
  assertV3Envelope(event, type, seq);

  Json remapped = remapV3References(event, static_cast<uint64_t>(target_seq), mapping_);
  mapping_.push_back(target_seq);
  Json rewritten = mapEventMessages(remapped, [&](Json message) {
    if (!message.contains("source") || !message["source"].is_object()) return message;
    const auto role = message.contains("role") ? asString(message["role"]) : std::nullopt;
    Json converted = rewriteV3MessageSource(message["source"], seq, role);
    if (converted == message["source"]) return message;
    message["source"] = std::move(converted);
    return message;
  });
  Json lifted = liftToolResult(std::move(rewritten));
  out.push_back(migrateV3EventContent(lifted));
}

uint64_t V3ToV4Stage::finish(std::vector<Json>& out) {
  (void)out;
  if (!cut_.has_value()) failMalformed("V3 inherited event count is unknown");
  if (!source_cut_.has_value()) failMalformed("V3 source inherited event count is unknown");
  std::map<std::string, Json> existing_catalogs;
  for (const auto& data : catalogs_) {
    const Json fact = catalogFact(data);
    const std::string id = fact["childId"].get<std::string>();
    if (existing_catalogs.count(id) > 0) failUnsupported("duplicate catalog child " + id);
    existing_catalogs[id] = fact;
  }
  if (input_source_cut_.has_value() && *source_cut_ != *input_source_cut_) {
    failMalformed("format v3 inherited cut disagrees with its source marker");
  }
  if (foreign_delivery_seq_.has_value() && (!header_.contains("parentSession") || *foreign_delivery_seq_ >= *source_cut_)) {
    failMalformed("current-generation delivery marker names the wrong Session");
  }
  // 原版 v3→v4 finish：为外部子会话证据补齐缺失的 subagent/catalog。
  // 日志里已有的同 childId 条目为准：createdAt 必须一致，已知描述符的 mode/label 不得冲突。
  for (const auto& source : candidates_) {
    const std::string id = source["childId"].get<std::string>();
    const std::optional<Json> fact = childCatalogFact(source);
    const auto existing = existing_catalogs.find(id);
    if (existing != existing_catalogs.end()) {
      const Json& known = existing->second;
      if (known["childCreatedAt"] != source["childCreatedAt"]) {
        failUnsupported(childCatalogSubject(source) + " conflicts with its parent catalog");
      }
      if (fact.has_value()) {
        for (const char* key : {"mode", "label"}) {
          const Json left = known.contains(key) ? known[key] : Json();
          const Json right = fact->contains(key) ? (*fact)[key] : Json();
          if (left != right) failUnsupported(childCatalogSubject(source) + " conflicts with its parent catalog");
        }
      }
      continue;
    }
    const Json entry = fact.has_value()
                          ? *fact
                          : Json{{"version", 1},
                                 {"childId", id},
                                 {"childCreatedAt", source["childCreatedAt"]},
                                 {"mode", "unknown"}};
    existing_catalogs[id] = entry;
    out.push_back(Json{{"type", "subagent/catalog"}, {"seq", next_seq_++}, {"time", time_}, {"data", entry}});
  }
  return *cut_;
}

std::vector<Json> migrateV3ToV4Stage(const Json& header, std::optional<uint64_t> source_inherited,
                                     std::vector<Json> events, uint64_t& out_inherited,
                                     const std::vector<Json>& children) {
  if (asSafeInteger(header.value("version", Json())) != std::optional<int64_t>(3)) failMalformed("expected format v3 header");
  checkExactKeys(header, {"version", "id", "createdAt", "isSeeded", "delegationDepth"},
                 {"cwd", "parentSession", "origin", "agentPreset"}, "format v3 header");
  if (!header.contains("id") || !header["id"].is_string()) failMalformed("format v3 header id must be a string");
  (void)requireCount(header, "createdAt", "format v3 header");
  (void)requireCount(header, "delegationDepth", "format v3 header");
  if (!header.contains("isSeeded") || !header["isSeeded"].is_boolean()) failMalformed("format v3 header isSeeded must be boolean");
  if (header.contains("origin") && header["origin"] != "subagent") failMalformed("released v3 header origin must be \"subagent\"");
  V3ToV4Stage stage(header, source_inherited, children);
  std::vector<Json> out;
  out.reserve(events.size() + 4);
  for (const auto& ev : events) stage.transformEvent(ev, out);
  out_inherited = stage.finish(out);
  return out;
}

}  // namespace dsh::compat::migration_detail
