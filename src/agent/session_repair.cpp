#include "agent/session_repair.h"

#include "agent/agent_inbox.h"
#include "agent/goal_state.h"

#include <algorithm>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>

namespace dsh::agent {

namespace {

inline constexpr const char* kInterruptedNotStartedText =
    "The tool call was interrupted before the Harness recorded it as started. Retry it if it is still needed.";
inline constexpr const char* kInterruptedOutcomeUnknownText =
    "The tool call was interrupted after it was recorded, but no result was durably recorded. Its outcome is unknown. "
    "Decide whether to retry from the tool semantics: retry only if the operation is read-only or idempotent; if it "
    "may have side effects, first verify external state or ask the user. Do not retry blindly.";
inline constexpr const char* kForkedNotStartedText =
    "The history inherited by this branch has no record of this tool call starting. The parent session may have "
    "executed it after the fork point. Decide whether to retry from the tool semantics: retry only if the operation is "
    "read-only or idempotent; if it may have side effects, first verify external state or ask the user. Do not retry "
    "blindly.";
inline constexpr const char* kForkedOutcomeUnknownText =
    "The history inherited by this branch records this tool call starting but does not include its result. The parent "
    "session may have completed it after the fork point. Decide whether to retry from the tool semantics: retry only "
    "if the operation is read-only or idempotent; if it may have side effects, first verify external state or ask the "
    "user. Do not retry blindly.";

struct PendingToolCall {
  std::string call_id;
  std::string name;
  std::string arguments;
  bool started = false;
  std::optional<compat::SessionSeq> call_seq;
};

bool isNonNegSafeIntString(std::string_view s) noexcept {
  if (s.empty()) return false;
  if (s.size() > 1 && s[0] == '0') return false;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
  }
  return s.size() <= 16;
}

bool isValidNotStartedRepair(const compat::SessionEvent& ev,
                             const nlohmann::json& data,
                             const nlohmann::json& msg,
                             const std::string& call_id) {
  if (!ev.source_event_seqs.empty()) return false;
  if (!data.contains("error") || !data["error"].is_object()) return false;
  const auto& err = data["error"];
  if (err.value("name", std::string{}) != "ToolNotStartedError" ||
      err.value("code", std::string{}) != "TOOL_NOT_STARTED" ||
      !msg.value("isError", false)) {
    return false;
  }
  const std::string id = msg.value("id", std::string{});
  const std::string interrupted_prefix = "interrupted-tool-result-" + call_id + "-";
  const std::string forked_prefix = "forked-tool-result-" + call_id + "-";
  std::string_view suffix;
  const char* expected_text = nullptr;
  if (id.starts_with(interrupted_prefix)) {
    suffix = std::string_view(id).substr(interrupted_prefix.size());
    expected_text = kInterruptedNotStartedText;
  } else if (id.starts_with(forked_prefix)) {
    suffix = std::string_view(id).substr(forked_prefix.size());
    expected_text = kForkedNotStartedText;
  } else {
    return false;
  }
  if (!isNonNegSafeIntString(suffix)) return false;
  if (!msg.contains("content") || !msg["content"].is_array() || msg["content"].size() != 1) return false;
  const auto& blk = msg["content"][0];
  return blk.is_object() &&
         blk.value("type", std::string{}) == "text" &&
         blk.value("text", std::string{}) == expected_text;
}

}  // namespace

std::vector<compat::SessionEvent> computeInterruptedTurnClosers(
    const std::vector<compat::SessionEvent>& events,
    compat::SessionSeq next_seq,
    int64_t now_ms,
    std::string_view turn_end_reason) {
  const std::string reason_kind = turn_end_reason.empty() ? std::string("interrupted") : std::string(turn_end_reason);
  const bool is_forked = (reason_kind == "forked");
  std::optional<int> open_turn;
  std::optional<int> open_step;
  std::optional<std::string> open_compaction_id;
  nlohmann::json open_compaction_turn = nullptr;
  std::optional<nlohmann::json> open_compaction_cmd;

  std::vector<PendingToolCall> pending_order;
  std::unordered_map<std::string, size_t> pending_idx;

  auto clearTools = [&]() {
    pending_order.clear();
    pending_idx.clear();
  };

  for (const auto& ev : events) {
    if (ev.type == "session/end-seed") {
      open_compaction_id.reset();
      open_compaction_turn = nullptr;
      open_compaction_cmd.reset();
      continue;
    }
    if (!ev.data.is_object()) continue;

    if (ev.type == "compaction/start") {
      open_compaction_id = ev.data.value("compactionId", std::string{});
      open_compaction_turn = ev.data.contains("turn") ? ev.data["turn"] : nlohmann::json(nullptr);
      if (ev.data.contains("sourceCommandId")) open_compaction_cmd = ev.data["sourceCommandId"];
      else open_compaction_cmd.reset();
    } else if (ev.type == "compaction/end") {
      open_compaction_id.reset();
      open_compaction_turn = nullptr;
      open_compaction_cmd.reset();
    } else if (ev.type == "turn/start") {
      open_turn = ev.data.value("turn", 1);
      open_step.reset();
      clearTools();
    } else if (ev.type == "turn/end") {
      open_turn.reset();
      open_step.reset();
      clearTools();
    } else if (ev.type == "step/start") {
      open_step = ev.data.value("step", 1);
      clearTools();
    } else if (ev.type == "step/end") {
      open_step.reset();
      clearTools();
    } else if (ev.type == "assistant/message" && open_step.has_value()) {
      if (ev.data.contains("message") && ev.data["message"].is_object() &&
          ev.data["message"].contains("content") && ev.data["message"]["content"].is_array()) {
        for (const auto& blk : ev.data["message"]["content"]) {
          if (!blk.is_object() || blk.value("type", std::string{}) != "tool-call") continue;
          const std::string cid = blk.value("id", std::string{});
          if (cid.empty() || pending_idx.contains(cid)) continue;
          pending_idx[cid] = pending_order.size();
          pending_order.push_back(PendingToolCall{
              cid,
              blk.value("name", std::string{}),
              blk.contains("arguments") && blk["arguments"].is_string()
                  ? blk["arguments"].get<std::string>()
                  : "{}",
              false,
          });
        }
      }
    } else if (ev.type == "tool/call" && open_step.has_value()) {
      const std::string cid = ev.data.value("callId", std::string{});
      if (auto it = pending_idx.find(cid); it != pending_idx.end()) {
        pending_order[it->second].started = true;
        pending_order[it->second].call_seq = ev.seq;
      }
    } else if (ev.type == "tool/result" && std::holds_alternative<bool>(ev.surface_op)) {
      std::string cid;
      if (ev.data.contains("message") && ev.data["message"].is_object()) {
        cid = ev.data["message"].value("toolCallId", std::string{});
      }
      if (auto it = pending_idx.find(cid); it != pending_idx.end()) {
        pending_order[it->second].call_id.clear();
        pending_idx.erase(it);
      }
    }
  }

  std::vector<compat::SessionEvent> closers;
  compat::SessionSeq seq = next_seq;

  // 1) 若崩溃发生在未闭合的压缩事务中，先补写带错误的 compaction/end
  if (open_compaction_id.has_value() && !open_compaction_id->empty()) {
    compat::SessionEvent ce;
    ce.type = "compaction/end";
    ce.seq = seq++;
    ce.time_ms = now_ms;
    ce.data = {
        {"compactionId", *open_compaction_id},
        {"turn", open_compaction_turn},
        {"error", "Compaction interrupted before completion"},
    };
    if (open_compaction_cmd.has_value()) {
      ce.data["sourceCommandId"] = *open_compaction_cmd;
    }
    closers.push_back(std::move(ce));
  }

  if (!open_turn.has_value()) {
    return closers;
  }

  // 2) 若存在开放的 step，按宣告顺序闭合全部未结算的工具调用，再闭合 step/end
  if (open_step.has_value()) {
    for (const auto& pt : pending_order) {
      if (pt.call_id.empty()) continue;
      const compat::SessionSeq tr_seq = seq++;
      const std::string msg_id =
          (is_forked ? "forked-tool-result-" : "interrupted-tool-result-") +
          pt.call_id + "-" + std::to_string(tr_seq);

      compat::SessionEvent tr;
      tr.type = "tool/result";
      tr.seq = tr_seq;
      tr.time_ms = now_ms;
      tr.surface_op = true;
      if (pt.started && pt.call_seq.has_value()) {
        tr.source_event_seqs = {*pt.call_seq};
      }

      const char* text = is_forked
                             ? (pt.started ? kForkedOutcomeUnknownText : kForkedNotStartedText)
                             : (pt.started ? kInterruptedOutcomeUnknownText : kInterruptedNotStartedText);
      const char* err_name = pt.started ? "ToolOutcomeUnknownError" : "ToolNotStartedError";
      const char* err_code = pt.started ? "TOOL_OUTCOME_UNKNOWN" : "TOOL_NOT_STARTED";

      tr.data = {
          {"turn", *open_turn},
          {"step", *open_step},
          {"message", {
              {"id", msg_id},
              {"role", "tool"},
              {"source", {{"kind", "tool"}, {"callId", pt.call_id}}},
              {"toolCallId", pt.call_id},
              {"isError", true},
              {"content", nlohmann::json::array({{{"type", "text"}, {"text", text}}})},
          }},
          {"error", {
              {"name", err_name},
              {"code", err_code},
              {"reason", text},
          }},
      };
      closers.push_back(std::move(tr));
    }

    compat::SessionEvent se;
    se.type = "step/end";
    se.seq = seq++;
    se.time_ms = now_ms;
    se.data = {{"turn", *open_turn}, {"step", *open_step}};
    closers.push_back(std::move(se));
  }

  // 3) 闭合开放的 turn/start
  compat::SessionEvent te;
  te.type = "turn/end";
  te.seq = seq++;
  te.time_ms = now_ms;
  te.data = {
      {"turn", *open_turn},
      {"reason", {{"kind", reason_kind}}},
  };
  closers.push_back(std::move(te));
  return closers;
}

uint64_t completedTurnPrefixCount(const std::vector<compat::SessionEvent>& events) noexcept {
  uint64_t safe_count = 0;
  bool open_compaction = false;
  std::optional<int> open_turn;

  for (size_t i = 0; i < events.size(); ++i) {
    const auto& ev = events[i];
    if (ev.type == "session/end-seed") {
      open_compaction = false;
    } else if (ev.type == "compaction/start") {
      open_compaction = true;
    } else if (ev.type == "compaction/end") {
      open_compaction = false;
    } else if (ev.type == "turn/start") {
      open_turn = (ev.data.is_object() && ev.data.contains("turn") && ev.data["turn"].is_number_integer())
                      ? ev.data["turn"].get<int>()
                      : 1;
    } else if (ev.type == "turn/end") {
      open_turn.reset();
    }
    if (!open_turn.has_value() && !open_compaction) {
      safe_count = static_cast<uint64_t>(i + 1);
    }
  }
  return safe_count;
}

std::optional<uint64_t> completedStepPrefixCount(const std::vector<compat::SessionEvent>& events) noexcept {
  std::optional<uint64_t> open_turn_start;
  struct StepBoundary {
    bool start = false;
    uint64_t seq = 0;
  };
  std::optional<StepBoundary> last_step;
  for (const auto& ev : events) {
    if (ev.type == "turn/start") {
      open_turn_start = ev.seq;
    } else if (ev.type == "turn/end") {
      open_turn_start.reset();
    } else if (ev.type == "step/start") {
      last_step = StepBoundary{true, ev.seq};
    } else if (ev.type == "step/end") {
      last_step = StepBoundary{false, ev.seq};
    }
  }
  // 与上游 forkPoint 对齐：仅当开放 turn 内最近步骤为尚未结束的 step/start 时排除该步骤起的事件。
  uint64_t end = events.size();
  if (open_turn_start.has_value() && last_step.has_value() && last_step->start &&
      last_step->seq > *open_turn_start) {
    end = last_step->seq;
  }
  if (end == 0) return std::nullopt;
  return end;
}

Result<void> validateV4Lifecycle(const std::vector<compat::SessionEvent>& events) {
  std::optional<int> turn;
  std::optional<int> step;
  int next_turn = 1;
  int next_step = 1;
  std::vector<compat::SessionSeq> surface;
  std::optional<compat::SessionSeq> protected_head;
  std::optional<std::string> compaction_id;
  std::optional<int> compaction_turn;
  bool compaction_summarized = false;
  std::unordered_map<std::string, PendingToolCall> tools;

  auto fail = [](std::string msg) -> Result<void> {
    return Error::make(ErrorDomain::Format, "V4_LIFECYCLE_VIOLATION", std::move(msg));
  };

  auto checkSpan = [&](const compat::SessionEvent& ev, const nlohmann::json& data) -> Result<void> {
    if (!data.contains("shadowedRange") || !data["shadowedRange"].is_object() ||
        !data.contains("shadowedSeqs") || !data["shadowedSeqs"].is_array()) {
      return fail(ev.type + " missing shadowedRange/shadowedSeqs");
    }
    const auto& r = data["shadowedRange"];
    const auto s_seq = r.value("start", compat::SessionSeq{UINT64_MAX});
    const auto e_seq = r.value("end", compat::SessionSeq{UINT64_MAX});
    auto first = std::find(surface.begin(), surface.end(), s_seq);
    auto last = (first == surface.end()) ? surface.end() : std::find(first, surface.end(), e_seq);
    if (first == surface.end() || last == surface.end()) {
      return fail(ev.type + " shadowedRange is not on current surface");
    }
    std::vector<compat::SessionSeq> actual(first, std::next(last));
    std::vector<compat::SessionSeq> declared;
    for (const auto& item : data["shadowedSeqs"]) {
      if (!item.is_number_unsigned() && !item.is_number_integer()) return fail("Invalid shadowedSeqs element");
      declared.push_back(item.get<compat::SessionSeq>());
    }
    if (actual != declared) {
      return fail(ev.type + " shadowedSeqs do not match active surface span");
    }
    if (protected_head.has_value() &&
        std::find(declared.begin(), declared.end(), *protected_head) != declared.end()) {
      return fail("compaction cannot shadow protected system head");
    }
    return Result<void>::success();
  };

  for (size_t idx = 0; idx < events.size(); ++idx) {
    const auto& ev = events[idx];
    if (ev.seq != static_cast<compat::SessionSeq>(idx)) {
      return fail("Non-contiguous seq at index " + std::to_string(idx));
    }
    if (!ev.data.is_object()) {
      return fail(ev.type + " data must be a JSON object");
    }
    const auto& data = ev.data;

    if (ev.type == "environment/change" && !compat::isValidEnvironmentChangeData(data)) {
      return fail("environment/change data must contain only a non-empty string id");
    }
    if (ev.type == "environment/change" && ev.ignorable) {
      return fail("environment/change must not be marked ignorable");
    }

    if ((ev.type == "system/message" || ev.type == "developer/message" || ev.type == "assistant/attempt") &&
        (!turn.has_value() || !step.has_value() ||
         data.value("turn", -1) != *turn || data.value("step", -1) != *step)) {
      return fail(ev.type + " must occur inside matching open turn and step");
    }
    if ((ev.type == "turn/start" || ev.type == "turn/end") && compaction_id.has_value()) {
      return fail(ev.type + " crosses an open compaction");
    }

    // 1) 折叠并校验 Surface 操作
    if (compat::isSurfaceEventType(ev.type)) {
      if (std::holds_alternative<std::monostate>(ev.surface_op)) {
        return fail(ev.type + " missing surfaceOp");
      }
      if (ev.type == "system/message" && !surface.empty() && !protected_head.has_value()) {
        return fail("system/message requires a protected first surface head");
      }
      if (std::holds_alternative<bool>(ev.surface_op)) {
        if (ev.type == "system/message" && surface.empty()) {
          protected_head = ev.seq;
        }
        surface.push_back(ev.seq);
      } else {
        const auto& rep = std::get<compat::SurfaceReplace>(ev.surface_op);
        if (rep.start_seq >= ev.seq || rep.end_seq >= ev.seq) {
          return fail(ev.type + " replacement cites non-earlier seq");
        }
        auto first = std::find(surface.begin(), surface.end(), rep.start_seq);
        auto last = (first == surface.end()) ? surface.end() : std::find(first, surface.end(), rep.end_seq);
        if (first == surface.end() || last == surface.end()) {
          return fail(ev.type + " replacement range is not on current surface");
        }
        std::vector<compat::SessionSeq> removed(first, std::next(last));
        for (auto rseq : removed) {
          if (std::find(ev.source_event_seqs.begin(), ev.source_event_seqs.end(), rseq) ==
              ev.source_event_seqs.end()) {
            return fail(ev.type + " sourceEventSeqs omit shadowed node " + std::to_string(rseq));
          }
        }
        if (protected_head.has_value() &&
            std::find(removed.begin(), removed.end(), *protected_head) != removed.end()) {
          if (ev.type != "system/message" || removed.size() != 1) {
            return fail("surface replacement cannot shadow protected system head");
          }
          protected_head = ev.seq;
        }
        auto it = surface.erase(first, std::next(last));
        surface.insert(it, ev.seq);
      }
    }

    // 2) 校验生命周期与因果配对
    if (ev.type == "turn/start") {
      if (turn.has_value() || data.value("turn", -1) != next_turn) {
        return fail("turn/start does not open expected turn " + std::to_string(next_turn));
      }
      turn = next_turn;
      next_step = 1;
      tools.clear();
    } else if (ev.type == "turn/end") {
      if (!turn.has_value() || data.value("turn", -1) != *turn || step.has_value()) {
        return fail("turn/end does not match open turn with no open step");
      }
      if (!tools.empty()) {
        return fail("turn/end leaves unresolved tool call " + tools.begin()->first);
      }
      turn.reset();
      ++next_turn;
    } else if (ev.type == "step/start") {
      if (!turn.has_value() || step.has_value() ||
          data.value("turn", -1) != *turn || data.value("step", -1) != next_step) {
        return fail("step/start does not match open turn and next step");
      }
      step = next_step;
    } else if (ev.type == "step/end") {
      if (!turn.has_value() || !step.has_value() ||
          data.value("turn", -1) != *turn || data.value("step", -1) != *step) {
        return fail("step/end does not match open turn and step");
      }
      if (!tools.empty()) {
        return fail("step/end leaves unresolved tool call " + tools.begin()->first);
      }
      step.reset();
      ++next_step;
    } else if (ev.type == "assistant/message") {
      if (!turn.has_value() || !step.has_value() ||
          data.value("turn", -1) != *turn || data.value("step", -1) != *step) {
        return fail("assistant/message outside matching open step");
      }
      const auto& msg = data.value("message", nlohmann::json::object());
      if (msg.contains("content") && msg["content"].is_array()) {
        for (const auto& blk : msg["content"]) {
          if (!blk.is_object() || blk.value("type", std::string{}) != "tool-call") continue;
          const std::string cid = blk.value("id", std::string{});
          if (cid.empty() || tools.contains(cid)) return fail("Duplicate or empty tool-call id " + cid);
          tools[cid] = PendingToolCall{
              cid,
              blk.value("name", std::string{}),
              blk.contains("arguments") && blk["arguments"].is_string() ? blk["arguments"].get<std::string>() : "",
              false,
          };
        }
      }
    } else if (ev.type == "tool/call") {
      if (!turn.has_value() || !step.has_value() ||
          data.value("turn", -1) != *turn || data.value("step", -1) != *step) {
        return fail("tool/call outside matching open step");
      }
      const std::string cid = data.value("callId", std::string{});
      auto it = tools.find(cid);
      if (it == tools.end() || it->second.started ||
          it->second.name != data.value("name", std::string{}) ||
          it->second.arguments != data.value("arguments", std::string{})) {
        return fail("tool/call " + cid + " does not match advertised tool call");
      }
      it->second.started = true;
    } else if (ev.type == "tool/result") {
      if (!std::holds_alternative<bool>(ev.surface_op)) {
        if (!turn.has_value()) return fail("replacement tool/result outside open turn");
      } else {
        if (!turn.has_value() || !step.has_value() ||
            data.value("turn", -1) != *turn || data.value("step", -1) != *step) {
          return fail("tool/result outside matching open step");
        }
        if (!data.contains("message") || !data["message"].is_object()) {
          return fail("tool/result missing message object");
        }
        const auto& msg = data["message"];
        if (msg.contains("toolName")) {
          return fail("tool/result message contains non-standard top-level toolName");
        }
        const std::string cid = msg.value("toolCallId", std::string{});
        const auto& src = msg.value("source", nlohmann::json::object());
        if (msg.value("role", std::string{}) != "tool" ||
            src.value("kind", std::string{}) != "tool" ||
            src.value("callId", std::string{}) != cid) {
          return fail("tool/result message has invalid V4 tool source/role");
        }
        auto it = tools.find(cid);
        if (it == tools.end()) {
          return fail("tool/result " + cid + " has no advertised tool call");
        }
        if (!it->second.started && !isValidNotStartedRepair(ev, data, msg, cid)) {
          return fail("tool/result " + cid + " without tool/call is not exact TOOL_NOT_STARTED repair");
        }
        tools.erase(it);
      }
    } else if (ev.type == "compaction/prune") {
      auto sp = checkSpan(ev, data);
      if (!sp) return sp.error();
    } else if (ev.type == "compaction/start") {
      if (compaction_id.has_value()) return fail("compaction/start overlaps open compaction");
      std::optional<int> owner;
      if (data.contains("turn") && data["turn"].is_number_integer()) owner = data["turn"].get<int>();
      if (owner != turn) return fail("compaction/start turn does not match open turn");
      compaction_id = data.value("compactionId", std::string{});
      if (compaction_id->empty()) return fail("compaction/start missing compactionId");
      compaction_turn = owner;
      compaction_summarized = false;
    } else if (ev.type == "compaction/summary") {
      if (!compaction_id.has_value() || data.value("compactionId", std::string{}) != *compaction_id ||
          compaction_summarized) {
        return fail("compaction/summary invalid or repeated");
      }
      auto sp = checkSpan(ev, data);
      if (!sp) return sp.error();
      compaction_summarized = true;
    } else if (ev.type == "compaction/end") {
      if (!compaction_id.has_value() || data.value("compactionId", std::string{}) != *compaction_id) {
        return fail("compaction/end without matching compaction/start");
      }
      if (!data.contains("error") && !compaction_summarized) {
        return fail("successful compaction/end requires compaction/summary");
      }
      compaction_id.reset();
      compaction_turn.reset();
      compaction_summarized = false;
    } else if (ev.type == "session/title") {
      if (!data.contains("messageSeqs") || !data["messageSeqs"].is_array() ||
          !data.contains("source") || !data["source"].is_object()) {
        return fail("session/title missing messageSeqs or source");
      }
      const bool is_user = (data["source"].value("kind", std::string{}) == "user");
      if (data["messageSeqs"].empty() != is_user) {
        return fail("session/title messageSeqs emptiness must match source.kind == user");
      }
      std::set<compat::SessionSeq> seen;
      for (const auto& s : data["messageSeqs"]) {
        if (!s.is_number_unsigned() && !s.is_number_integer()) return fail("Invalid messageSeqs item");
        const auto mseq = s.get<compat::SessionSeq>();
        if (mseq >= ev.seq || !seen.insert(mseq).second || events[mseq].type != "user/message") {
          return fail("session/title messageSeqs must cite distinct earlier user/message events");
        }
      }
    } else if (ev.type == "session/end-seed") {
      compaction_id.reset();
      compaction_turn.reset();
      compaction_summarized = false;
    }
  }
  return Result<void>::success();
}

std::vector<compat::SessionEvent> computeForkResetEvents(
    const std::vector<compat::SessionEvent>& events,
    compat::SessionSeq next_seq,
    int64_t now_ms,
    bool is_sidechat) {
  std::vector<compat::SessionEvent> out;
  auto pushEvent = [&](compat::SessionEvent ev) {
    ev.seq = next_seq++;
    out.push_back(std::move(ev));
  };

  // 所有分支均不继承源会话的排队输入（避免父会话忙碌期分叉出自动重放旧排队的子会话）
  AgentInbox inherited_inbox;
  inherited_inbox.hydrateFromEvents(events);
  if (inherited_inbox.hasNextTurnWork()) {
    for (auto& ev : inherited_inbox.clear(now_ms)) {
      pushEvent(std::move(ev));
    }
  }

  if (!is_sidechat) return out;

  // 侧边对话额外剥离源会话的 Plan 模式、Todo 清单与 Goal 状态
  bool plan_active = false;
  for (const auto& ev : events) {
    if (ev.type == "plan/mode" && ev.data.is_object()) {
      if (ev.data.contains("active") && ev.data["active"].is_boolean()) {
        plan_active = ev.data["active"].get<bool>();
      } else if (ev.data.contains("enabled") && ev.data["enabled"].is_boolean()) {
        plan_active = ev.data["enabled"].get<bool>();
      }
    }
  }
  if (plan_active) {
    pushEvent({"plan/mode", 0, now_ms, {{"active", false}}});
  }

  bool has_todos = false;
  for (size_t i = events.size(); i > 0; --i) {
    const auto& ev = events[i - 1];
    if (ev.type == "todo/write" || ev.type == "todo/update") {
      has_todos = ev.data.is_object() && ev.data.contains("todos") &&
                  ev.data["todos"].is_array() && !ev.data["todos"].empty();
      break;
    }
    if (ev.type == "tool/result" && ev.data.is_object() &&
        ev.data.value("name", std::string{}) == "todo_write" &&
        !ev.data.value("isError", false) && ev.data.contains("meta") &&
        ev.data["meta"].is_object() && ev.data["meta"].contains("todos") &&
        ev.data["meta"]["todos"].is_array()) {
      has_todos = !ev.data["meta"]["todos"].empty();
      break;
    }
  }
  if (has_todos) {
    pushEvent({"todo/write", 0, now_ms, {{"todos", nlohmann::json::array()}}});
  }

  if (auto active_goal = reconstructActiveGoal(events); active_goal.has_value()) {
    // 目标清除墓碑必须递增 revision，满足 V4 回放校验（cleared.revision === current.revision + 1）
    ++active_goal->revision;
    pushEvent({"goal/change", 0, now_ms, buildGoalClearData(*active_goal, now_ms)});
  }
  return out;
}

}  // namespace dsh::agent
