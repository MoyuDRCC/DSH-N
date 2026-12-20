#include "compat/session_migration_internal.h"

#include <cmath>
#include <optional>
#include <string>
#include <utility>

namespace dsh::compat::migration_detail {

namespace {

// 原版 dsh-llm AssistantStreamAccumulator 的 C++ 端口：把连续 delta 压成紧凑 run，其余 chunk 原样保留
struct StreamRecord {
  Json record;
  int64_t last_time = 0;  // 仅紧凑 run 使用；序列化时丢弃
};

std::optional<int64_t> safeGap(int64_t previous, int64_t next) {
  const int64_t gap = next - previous;
  if (gap < -kMaxSafeInteger || gap > kMaxSafeInteger) return std::nullopt;
  return gap;
}

int64_t nonNegativeIndex(const Json& chunk, const std::string& type) {
  if (!chunk.contains("index")) failMalformed(type + " index must be a non-negative safe integer");
  const auto index = asCount(chunk["index"]);
  if (!index) failMalformed(type + " index must be a non-negative safe integer");
  return *index;
}

class AssistantStreamAccumulator {
 public:
  void push(int64_t time, const Json& chunk) {
    if (!chunk.is_object()) failMalformed("Assistant stream chunk must be a JSON object");
    const auto type_opt = chunk.contains("type") ? asString(chunk["type"]) : std::nullopt;
    if (!type_opt) failMalformed("Assistant stream chunk type must be a string");
    const std::string type = *type_opt;
    if (type == "text-delta" || type == "reasoning-delta") {
      const int64_t index = nonNegativeIndex(chunk, type);
      if (!chunk.contains("text") || !chunk["text"].is_string()) failMalformed(type + " text must be a string");
      const std::string run_type = type == "text-delta" ? "text-chunks" : "reasoning-chunks";
      if (!records_.empty() && records_.back().record["type"] == run_type && records_.back().record["index"] == index) {
        if (const auto gap = safeGap(records_.back().last_time, time)) {
          records_.back().record["dt"].push_back(*gap);
          records_.back().record["texts"].push_back(chunk["text"]);
          records_.back().last_time = time;
          return;
        }
      }
      Json rec = {{"type", run_type}, {"time0", time}, {"index", index}, {"dt", Json::array()}, {"texts", Json::array({chunk["text"]})}};
      records_.push_back(StreamRecord{std::move(rec), time});
      return;
    }
    if (type == "tool-call-delta") {
      const int64_t index = nonNegativeIndex(chunk, type);
      if (!chunk.contains("id") || !chunk["id"].is_string()) failMalformed("tool-call-delta id must be a string");
      if (chunk.contains("name") && !chunk["name"].is_string()) failMalformed("tool-call-delta name must be a string");
      if (!chunk.contains("argumentsDelta") || !chunk["argumentsDelta"].is_string()) {
        failMalformed("tool-call-delta argumentsDelta must be a string");
      }
      const std::string id = chunk["id"].get<std::string>();
      const bool has_name = chunk.contains("name");
      const bool empty_name = has_name && chunk["name"].get_ref<const std::string&>().empty();
      // 空 id 或空 name 的 delta 不能压成 run，原样保留为 chunk 记录
      if (id.empty() || empty_name) {
        pushRaw(time, chunk);
        return;
      }
      if (!records_.empty() && records_.back().record["type"] == "tool-call-chunks" &&
          records_.back().record["index"] == index && records_.back().record["id"] == id) {
        const bool same_name = records_.back().record.contains("name") == has_name &&
                               (!has_name || records_.back().record["name"] == chunk["name"]);
        if (same_name) {
          if (const auto gap = safeGap(records_.back().last_time, time)) {
            records_.back().record["dt"].push_back(*gap);
            records_.back().record["args"].push_back(chunk["argumentsDelta"]);
            records_.back().last_time = time;
            return;
          }
        }
      }
      Json rec = {{"type", "tool-call-chunks"},
                  {"time0", time},
                  {"index", index},
                  {"dt", Json::array()},
                  {"id", id},
                  {"args", Json::array({chunk["argumentsDelta"]})}};
      if (has_name) rec["name"] = chunk["name"];
      records_.push_back(StreamRecord{std::move(rec), time});
      return;
    }
    if (type == "block-start" || type == "block-end" || type == "usage" || type == "finish") {
      pushRaw(time, chunk);
      return;
    }
    failMalformed("AssistantStreamAccumulator.push: unsupported chunk type " + type);
  }

  std::vector<StreamRecord> snapshot() const {
    std::vector<StreamRecord> out;
    out.reserve(records_.size());
    for (const auto& record : records_) out.push_back(StreamRecord{record.record, 0});
    return out;
  }

 private:
  void pushRaw(int64_t time, const Json& chunk) {
    Json rec = {{"type", "chunk"}, {"time", time}, {"chunk", chunk}};
    records_.push_back(StreamRecord{std::move(rec), 0});
  }
  std::vector<StreamRecord> records_;
};

int64_t recordLastTime(const Json& record) {
  if (record.at("type") == "chunk") return record.at("time").get<int64_t>();
  int64_t time = record.at("time0").get<int64_t>();
  for (const auto& gap : record.at("dt")) time += gap.get<int64_t>();
  return time;
}

struct Span {
  uint64_t first_seq = 0;
  uint64_t event_count = 0;
};

struct AttemptGroup {
  int64_t turn = 0;
  int64_t step = 0;
  std::vector<Span> spans;
  std::vector<StreamRecord> stream;
  std::optional<AssistantStreamAccumulator> accumulator;
  uint64_t chunk_count = 0;
  std::optional<uint64_t> last_chunk_seq;
  std::optional<int64_t> last_chunk_time;
  bool terminal = false;
};

AttemptGroup attemptGroup(int64_t turn, int64_t step) {
  AttemptGroup group;
  group.turn = turn;
  group.step = step;
  return group;
}

struct PendingAttempt {
  AttemptGroup group;
  std::vector<Json> after_last_chunk;
};

// 把快照记录并入流的尾部 run（条件允许时拼接 dt/members）
void appendStreamRecord(AttemptGroup& group, Json record, int64_t last_time) {
  const std::string rtype = record.at("type").get<std::string>();
  if (!group.stream.empty() && rtype != "chunk" && group.stream.back().record.at("type") == rtype) {
    StreamRecord& prev = group.stream.back();
    const int64_t gap = record.at("time0").get<int64_t>() - prev.last_time;
    const bool gap_ok = gap >= -kMaxSafeInteger && gap <= kMaxSafeInteger;
    if (gap_ok && prev.record.at("index") == record.at("index")) {
      if (rtype == "tool-call-chunks") {
        const bool has_prev_name = prev.record.contains("name");
        const bool has_name = record.contains("name");
        const bool same_name = (!has_prev_name && !has_name) ||
                               (has_prev_name && has_name && prev.record["name"] == record["name"]);
        if (prev.record.at("id") == record.at("id") && same_name) {
          prev.record["dt"].push_back(gap);
          for (const auto& value : record["dt"]) prev.record["dt"].push_back(value);
          for (const auto& value : record["args"]) prev.record["args"].push_back(value);
          prev.last_time = last_time;
          return;
        }
      } else {
        prev.record["dt"].push_back(gap);
        for (const auto& value : record["dt"]) prev.record["dt"].push_back(value);
        for (const auto& value : record["texts"]) prev.record["texts"].push_back(value);
        prev.last_time = last_time;
        return;
      }
    }
  }
  group.stream.push_back(StreamRecord{std::move(record), last_time});
}

void flushAccumulator(AttemptGroup& group) {
  if (!group.accumulator.has_value()) return;
  const auto records = group.accumulator->snapshot();
  group.accumulator.reset();
  for (const auto& record : records) appendStreamRecord(group, record.record, recordLastTime(record.record));
}

Json streamOf(AttemptGroup& group) {
  flushAccumulator(group);
  Json stream = Json::array();
  for (const auto& record : group.stream) stream.push_back(record.record);
  return stream;
}

struct V1State {
  Json header;
  std::string session_id;
  bool is_seeded = false;
  uint64_t source_cut = 0;
  std::vector<int64_t> mapping;  // source seq → target seq；仍为 -1 表示尚未产出或已被 chunk 吞并
  bool has_open_turn = false;
  int64_t open_turn = 0;
  bool has_open_step = false;
  int64_t open_step = 0;
  bool previous_is_next_turn_splice = false;
  std::optional<PendingAttempt> pending;
  int64_t target_seq = 0;
  std::optional<uint64_t> target_cut;
  int64_t last_time = 0;
};

void flushBuffered(V1State& st, PendingAttempt& pending, std::vector<Json>& out);

void ensureTargetCut(V1State& st, int64_t origin, int64_t time, const std::string& type, std::vector<Json>& out) {
  if (!st.is_seeded || st.target_cut.has_value() || origin < static_cast<int64_t>(st.source_cut)) return;
  st.target_cut = static_cast<uint64_t>(st.target_seq);
  if (origin == static_cast<int64_t>(st.source_cut) && type == "session/end-seed") return;
  out.push_back(Json{{"type", "session/end-seed"},
                     {"seq", st.target_seq},
                     {"time", time},
                     {"data", {{"inherited", true}}}});
  st.target_seq++;
}

// v1 引用重映射：sourceEventSeqs、surfaceOp 的 start/end、sourceEventSeq、shadowedRange/Seqs、messageSeqs
Json remapV1References(const Json& source, int64_t target_seq, const V1State& st) {
  auto map_one = [&](const Json& value, const std::string& label) -> int64_t {
    const auto source_seq = asCount(value);
    if (!source_seq || static_cast<size_t>(*source_seq) >= st.mapping.size()) {
      failUnsupported(label + " references unrecognized source seq");
    }
    const int64_t mapped = st.mapping[static_cast<size_t>(*source_seq)];
    if (mapped < 0) {
      failUnsupported(label + " targets consumed assistant/chunk " + std::to_string(*source_seq));
    }
    return mapped;
  };
  auto map_list = [&](const Json& value, const std::string& label) -> Json {
    if (!value.is_array()) failMalformed(label + " must be an array");
    Json out = Json::array();
    for (const auto& item : value) out.push_back(map_one(item, label));
    return out;
  };
  const std::string type = source.at("type").get<std::string>();
  const int64_t seq = requireCount(source, "seq", "format v1 event");
  const std::string label = type + " " + std::to_string(seq);
  Json data = source.at("data");
  if (type == "command/done") {
    if (data.contains("sourceEventSeq")) data["sourceEventSeq"] = map_one(data["sourceEventSeq"], label + " sourceEventSeq");
  } else if (type == "compaction/summary" || type == "compaction/prune") {
    if (!data.contains("shadowedRange") || !data["shadowedRange"].is_object()) failMalformed(label + " shadowedRange must be an object");
    Json range = data["shadowedRange"];
    range["start"] = map_one(range["start"], label + " shadowedRange start");
    range["end"] = map_one(range["end"], label + " shadowedRange end");
    data["shadowedRange"] = std::move(range);
    data["shadowedSeqs"] = map_list(data["shadowedSeqs"], label + " shadowedSeqs");
  } else if (type == "session/title" || type == "session/title-llm-request") {
    data["messageSeqs"] = map_list(data["messageSeqs"], label + " messageSeqs");
  }
  Json out = source;
  out["seq"] = target_seq;
  out["data"] = std::move(data);
  if (source.contains("sourceEventSeqs")) out["sourceEventSeqs"] = map_list(source["sourceEventSeqs"], label + " sources");
  if (source.contains("surfaceOp")) {
    const Json& op = source["surfaceOp"];
    if (op.is_object()) {
      out["surfaceOp"] = Json{{"op", "replace"},
                              {"start", map_one(op["start"], label + " surface start")},
                              {"end", map_one(op["end"], label + " surface end")}};
    }
  }
  return out;
}

void emitSource(V1State& st, Json event, std::vector<Json>& out) {
  const uint64_t seq = static_cast<uint64_t>(requireCount(event, "seq", "format v1 event"));
  const std::string type = event.at("type").get<std::string>();
  const int64_t time = requireSafeInteger(event, "time", "format v1 " + eventLabel(event));
  if (st.is_seeded && seq == st.source_cut && type == "session/end-seed") {
    event["data"] = Json{{"inherited", true}};
  }
  ensureTargetCut(st, static_cast<int64_t>(seq), time, type, out);
  st.mapping[static_cast<size_t>(seq)] = st.target_seq;
  out.push_back(remapV1References(event, st.target_seq, st));
  st.target_seq++;
}

void emitGenerated(V1State& st, uint64_t origin, Json event, std::vector<Json>& out) {
  const int64_t time = requireSafeInteger(event, "time", "format v1 generated event");
  const std::string type = event.at("type").get<std::string>();
  ensureTargetCut(st, static_cast<int64_t>(origin), time, type, out);
  out.push_back(remapV1References(event, st.target_seq, st));
  st.target_seq++;
}

void flushBuffered(V1State& st, PendingAttempt& pending, std::vector<Json>& out) {
  for (auto& event : pending.after_last_chunk) emitSource(st, std::move(event), out);
  pending.after_last_chunk.clear();
}

void finishAttempt(V1State& st, std::vector<Json>& out) {
  if (!st.pending.has_value()) return;
  PendingAttempt pending = std::move(*st.pending);
  st.pending.reset();
  const uint64_t origin = *pending.group.last_chunk_seq;
  const int64_t time = *pending.group.last_chunk_time;
  Json stream = streamOf(pending.group);
  Json attempt = {{"type", "assistant/attempt"},
                  {"seq", origin},
                  {"time", time},
                  {"data", {{"turn", pending.group.turn}, {"step", pending.group.step}, {"stream", std::move(stream)}}}};
  emitGenerated(st, origin, std::move(attempt), out);
  flushBuffered(st, pending, out);
}

void assertChunkEnvelope(const Json& event) {
  const uint64_t seq = static_cast<uint64_t>(requireCount(event, "seq", "format v1 event"));
  const std::string missing = "";
  checkExactKeys(event, {"type", "seq", "time", "data"}, {"ignorable", "sourceEventSeqs", "surfaceOp"}, "assistant/chunk " + std::to_string(seq));
  if (event.contains("ignorable") && event["ignorable"] != true) failMalformed("assistant/chunk " + std::to_string(seq) + " ignorable must be true when present");
  if (!event.at("data").is_object()) failMalformed("assistant/chunk " + std::to_string(seq) + " data must be an object");
  (void)missing;
}

void recordChunkSpan(AttemptGroup& group, uint64_t first_seq, uint64_t event_count, int64_t last_time) {
  if (!group.spans.empty() && group.spans.back().first_seq + group.spans.back().event_count == first_seq) {
    group.spans.back().event_count += event_count;
  } else {
    group.spans.push_back(Span{first_seq, event_count});
  }
  group.chunk_count += event_count;
  group.last_chunk_seq = first_seq + event_count - 1;
  group.last_chunk_time = last_time;
}

void assertAttemptCut(const V1State& st, const AttemptGroup& group, uint64_t member) {
  const uint64_t first = group.spans.empty() ? member : group.spans.front().first_seq;
  if ((first < st.source_cut) != (member < st.source_cut)) {
    failUnsupported("inherited Session cut " + std::to_string(st.source_cut) + " splits one Assistant attempt");
  }
}

void assertAttemptRange(const V1State& st, uint64_t first, uint64_t last) {
  if ((first < st.source_cut) != (last < st.source_cut)) {
    failUnsupported("inherited Session cut " + std::to_string(st.source_cut) + " splits one Assistant attempt");
  }
}

bool matchesChunkSources(const AttemptGroup& group, const Json& sources) {
  if (!sources.is_array() || sources.size() != group.chunk_count) return false;
  size_t index = 0;
  for (const auto& span : group.spans) {
    for (uint64_t offset = 0; offset < span.event_count; ++offset) {
      const auto n = asCount(sources[index]);
      if (!n || static_cast<uint64_t>(*n) != span.first_seq + offset) return false;
      ++index;
    }
  }
  return true;
}

Json messageEvent(const Json& source, AttemptGroup& group) {
  Json data = source.at("data");
  data["stream"] = streamOf(group);
  Json out = source;
  out.erase("sourceEventSeqs");
  out["data"] = std::move(data);
  return out;
}

void transformChunk(V1State& st, Json event, std::vector<Json>& out) {
  const uint64_t seq = static_cast<uint64_t>(requireCount(event, "seq", "format v1 event"));
  const int64_t time = requireSafeInteger(event, "time", "assistant/chunk");
  const Json& data = event.at("data");
  const int64_t turn = requireCount(data, "turn", "assistant/chunk data");
  const int64_t step = requireCount(data, "step", "assistant/chunk data");
  if (!data.contains("chunk") || !data["chunk"].is_object()) failMalformed("assistant/chunk " + std::to_string(seq) + " chunk must be an object");
  const Json& chunk = data["chunk"];
  if (st.pending.has_value() &&
      (st.pending->group.terminal || st.pending->group.turn != turn || st.pending->group.step != step)) {
    finishAttempt(st, out);
  } else if (st.pending.has_value()) {
    flushBuffered(st, *st.pending, out);
  }
  if (!st.pending.has_value()) st.pending = PendingAttempt{attemptGroup(turn, step), {}};
  assertAttemptCut(st, st.pending->group, seq);
  if (!st.pending->group.accumulator.has_value()) st.pending->group.accumulator.emplace();
  st.pending->group.accumulator->push(time, chunk);
  recordChunkSpan(st.pending->group, seq, 1, time);
  const auto chunk_type = chunk.contains("type") ? asString(chunk["type"]) : std::nullopt;
  if (chunk_type && *chunk_type == "finish") st.pending->group.terminal = true;
}

void transformMessage(V1State& st, Json event, std::vector<Json>& out) {
  const uint64_t seq = static_cast<uint64_t>(requireCount(event, "seq", "format v1 event"));
  const Json& data = event.at("data");
  const int64_t turn = requireCount(data, "turn", "assistant/message data");
  const int64_t step = requireCount(data, "step", "assistant/message data");
  if (st.pending.has_value() && (st.pending->group.turn != turn || st.pending->group.step != step)) {
    finishAttempt(st, out);
    AttemptGroup empty_group = attemptGroup(turn, step);
    emitSource(st, messageEvent(event, empty_group), out);
    return;
  }
  if (!event.contains("sourceEventSeqs")) {
    if (st.pending.has_value()) {
      failUnsupported("assistant/message " + std::to_string(seq) + " does not cite its complete v1 chunk attempt");
    }
    AttemptGroup empty_group = attemptGroup(turn, step);
    emitSource(st, messageEvent(event, empty_group), out);
    return;
  }
  const Json& sources = event["sourceEventSeqs"];
  if (!sources.is_array()) failMalformed("assistant/message " + std::to_string(seq) + " sourceEventSeqs must be an array");
  if (sources.empty()) {
    finishAttempt(st, out);
    AttemptGroup empty_group = attemptGroup(turn, step);
    emitSource(st, messageEvent(event, empty_group), out);
    return;
  }
  if (!st.pending.has_value() || !matchesChunkSources(st.pending->group, sources)) {
    failUnsupported("assistant/message " + std::to_string(seq) + " chunk references are not one complete ordered attempt");
  }
  assertAttemptCut(st, st.pending->group, seq);
  st.pending->group.terminal = true;
  flushBuffered(st, *st.pending, out);
  Json message = messageEvent(event, st.pending->group);
  emitSource(st, std::move(message), out);
  st.pending.reset();
}

void transformRun(V1State& st, const ChunkRun& run, std::vector<Json>& out) {
  st.previous_is_next_turn_splice = false;
  st.last_time = run.last_time;
  if (st.pending.has_value() &&
      (st.pending->group.terminal || st.pending->group.turn != run.turn || st.pending->group.step != run.step)) {
    finishAttempt(st, out);
  } else if (st.pending.has_value()) {
    flushBuffered(st, *st.pending, out);
  }
  if (!st.pending.has_value()) st.pending = PendingAttempt{attemptGroup(run.turn, run.step), {}};
  assertAttemptRange(st, run.first_seq, run.first_seq + run.event_count - 1);
  flushAccumulator(st.pending->group);
  appendStreamRecord(st.pending->group, run.record, run.last_time);
  recordChunkSpan(st.pending->group, run.first_seq, run.event_count, run.last_time);
}

void transformReleasedEvent(V1State& st, Json event, std::vector<Json>& out) {
  const uint64_t seq = static_cast<uint64_t>(requireCount(event, "seq", "format v1 event"));
  const std::string type = event.at("type").get<std::string>();
  const int64_t time = requireSafeInteger(event, "time", "format v1 " + eventLabel(event));
  if (type == "assistant/chunk") assertChunkEnvelope(event);
  if (!isReleasedV0EventType(type)) {
    failUnsupported("format v1 contains unknown event type \"" + type + "\" at seq " + std::to_string(seq));
  }
  if (type != "assistant/chunk") checkHistoricalPayloadKeys(event, 1);
  const Json& data = event.at("data");
  if (!data.is_object()) failMalformed("format v1 " + eventLabel(event) + " data must be an object");

  // 旧 v1 轮次重启：next-turn 注入后紧跟下一轮 turn/start 且上一轮未闭合 → 视为 interrupted 关闭
  std::optional<Json> interrupted;
  if (type == "turn/start" && st.has_open_turn && !st.has_open_step && st.previous_is_next_turn_splice) {
    const auto turn = asSafeInteger(data.contains("turn") ? data["turn"] : Json());
    if (turn && *turn == st.open_turn + 1) {
      interrupted = Json{{"type", "turn/end"},
                         {"seq", static_cast<int64_t>(seq)},
                         {"time", time},
                         {"data", {{"turn", st.open_turn}, {"reason", {{"kind", "interrupted"}}}}}};
    }
  }
  if (type == "turn/start" && st.has_open_turn && !interrupted.has_value()) {
    failUnsupported("turn/start does not close the prior turn");
  }
  if (type == "session-log-deepseek/delivery-accepted") {
    const bool inherited = st.header.contains("parentSession") && seq < st.source_cut;
    if (data.contains("sessionFormatVersion") && asSafeInteger(data["sessionFormatVersion"]) == std::optional<int64_t>(1) &&
        !inherited && (!data.contains("sessionId") || data["sessionId"] != st.session_id)) {
      failUnsupported("current-generation delivery marker names the wrong Session");
    }
  }
  if (type == "turn/start") {
    st.has_open_turn = true;
    st.open_turn = requireCount(data, "turn", "turn/start data");
    st.has_open_step = false;
  } else if (type == "turn/end") {
    st.has_open_turn = false;
    st.has_open_step = false;
  } else if (type == "step/start") {
    st.has_open_step = true;
    st.open_step = requireCount(data, "step", "step/start data");
  } else if (type == "step/end") {
    st.has_open_step = false;
  }
  st.previous_is_next_turn_splice = type == "agent/inbox/spliced" && data.contains("target") && data["target"] == "next-turn" &&
                                     data.contains("inserted") && data["inserted"].is_array() && !data["inserted"].empty();
  st.last_time = time;
  if (interrupted.has_value()) {
    finishAttempt(st, out);
    emitGenerated(st, seq, std::move(*interrupted), out);
  }

  // 旧 v1 目标变更内嵌在 user/message.source.change：拆成 goal/change + 普通 plugin 来源消息
  if (type == "user/message" && data.contains("source") && data["source"].is_object() &&
      data["source"].contains("kind") && data["source"]["kind"] == "goal" && data["source"].contains("change")) {
    Json change = {{"type", "goal/change"},
                   {"seq", static_cast<int64_t>(seq)},
                   {"time", time},
                   {"data", data["source"]["change"]}};
    Json message = event;
    message["data"]["source"] = Json{{"kind", "plugin"}, {"plugin", "goal"}};
    emitGenerated(st, seq, std::move(change), out);
    emitSource(st, std::move(message), out);
    return;
  }

  if (type == "assistant/chunk") {
    transformChunk(st, std::move(event), out);
    return;
  }
  if (type == "assistant/message") {
    transformMessage(st, std::move(event), out);
    return;
  }
  if (type == "turn/end" || type == "step/end" || type == "llm/retry" || type == "llm/retry-started") {
    finishAttempt(st, out);
    emitSource(st, std::move(event), out);
    return;
  }
  if (st.pending.has_value()) {
    st.pending->after_last_chunk.push_back(std::move(event));
    return;
  }
  emitSource(st, std::move(event), out);
}

}  // namespace

std::vector<Json> migrateV1ToV2Stage(const Json& header, std::optional<uint64_t> source_inherited,
                                     std::vector<Item> items, uint64_t& out_inherited) {
  if (asSafeInteger(header.value("version", Json())) != std::optional<int64_t>(1)) failMalformed("expected format v1 header");
  checkExactKeys(header, {"version", "id", "createdAt", "isSeeded", "delegationDepth"},
                 {"cwd", "parentSession", "origin", "agentPreset"}, "format v1 header");
  if (!header.contains("id") || !header["id"].is_string()) failMalformed("format v1 header id must be a string");
  (void)requireCount(header, "createdAt", "format v1 header");
  (void)requireCount(header, "delegationDepth", "format v1 header");
  if (!header.contains("isSeeded") || !header["isSeeded"].is_boolean()) failMalformed("format v1 header isSeeded must be boolean");
  if (!source_inherited.has_value()) failMalformed("format v1 inherited event count is missing");
  V1State st;
  st.header = header;
  st.session_id = header["id"].get<std::string>();
  st.is_seeded = header["isSeeded"].get<bool>();
  st.source_cut = *source_inherited;
  st.last_time = requireCount(header, "createdAt", "format v1 header");
  if (!st.is_seeded && st.source_cut != 0) failMalformed("unseeded format v1 Session has inherited events");
  uint64_t total_seq_count = 0;
  for (const auto& item : items) total_seq_count += item.run ? item.run->event_count : 1;
  if (st.source_cut > total_seq_count) failMalformed("Session inheritedEventCount exceeds its event count");
  st.mapping.assign(static_cast<size_t>(total_seq_count), -1);
  if (!st.is_seeded) st.target_cut = uint64_t{0};

  std::vector<Json> out;
  out.reserve(static_cast<size_t>(total_seq_count) + 4);
  for (auto& item : items) {
    if (item.run.has_value()) {
      transformRun(st, *item.run, out);
    } else {
      transformReleasedEvent(st, std::move(item.event), out);
    }
  }
  finishAttempt(st, out);
  if (st.is_seeded && !st.target_cut.has_value()) {
    st.target_cut = static_cast<uint64_t>(st.target_seq);
    out.push_back(Json{{"type", "session/end-seed"},
                       {"seq", st.target_seq},
                       {"time", st.last_time},
                       {"data", {{"inherited", true}}}});
    st.target_seq++;
  }
  if (!st.target_cut.has_value()) failMalformed("format v1 seeded Session lacks an inherited end-seed marker");
  out_inherited = *st.target_cut;
  return out;
}

}  // namespace dsh::compat::migration_detail
