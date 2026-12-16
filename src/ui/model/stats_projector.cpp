#include "ui/model/stats_projector.h"

#include "base/utf.h"
#include "llm/types.h"

#include <algorithm>
#include <optional>
#include <unordered_map>

namespace dsh::ui {

ToolPillTone classifyStatsToolTone(std::string_view n) noexcept {
  if (n == "read" || n == "read_file" || n == "read_image" || n == "list_dir" || n == "load_workspace_dependencies") {
    return ToolPillTone::Read;
  }
  if (n == "edit" || n == "write" || n == "apply_patch" || n == "str_replace_editor") {
    return ToolPillTone::Edit;
  }
  if (n == "bash" || n == "pwsh" || n == "run_shell" || n == "shell" || n == "job_output" || n == "kill_job") {
    return ToolPillTone::Shell;
  }
  if (n == "grep" || n == "glob" || n == "search_files" || n == "lsp") {
    return ToolPillTone::Search;
  }
  if (n == "web_search" || n == "web_fetch" || n.starts_with("browser_")) {
    return ToolPillTone::Web;
  }
  if (n == "subagent" || n == "workflow" || n.starts_with("subagent_") || n.starts_with("team_")) {
    return ToolPillTone::Subagent;
  }
  if (n.starts_with("mcp__") || n.find("mcp") != std::string_view::npos) {
    return ToolPillTone::Mcp;
  }
  return ToolPillTone::Other;
}

SessionStatsTable projectSessionStatsTable(const std::vector<compat::SessionEvent>& events) {
  SessionStatsTable table;
  std::optional<size_t> cur_turn_idx;
  std::optional<size_t> cur_step_idx;
  int64_t turn_start_ms = 0;
  int64_t step_start_ms = 0;
  bool step_has_ttft = false;
  int64_t ttft_sum = 0;
  int ttft_count = 0;
  std::wstring active_model;
  struct PendingCallRef {
    int64_t start_ms = 0;
    size_t turn_idx = 0;
    size_t step_idx = 0;
    size_t call_idx = 0;
  };
  std::unordered_map<std::string, PendingCallRef> pending_calls;

  auto ensureTurn = [&](int tnum) -> size_t {
    if (!cur_turn_idx.has_value() || (tnum > 0 && table.turns[*cur_turn_idx].turn != tnum)) {
      table.turns.push_back(StatsTurnRow{tnum > 0 ? tnum : static_cast<int>(table.turns.size() + 1)});
      cur_turn_idx = table.turns.size() - 1;
      cur_step_idx.reset();
    }
    return *cur_turn_idx;
  };

  auto ensureStep = [&](int snum) -> std::pair<size_t, size_t> {
    const size_t ti = ensureTurn(cur_turn_idx.has_value() ? table.turns[*cur_turn_idx].turn : 1);
    auto& t = table.turns[ti];
    if (!cur_step_idx.has_value() || (snum > 0 && t.steps[*cur_step_idx].step != snum)) {
      StatsStepRow row{snum > 0 ? snum : static_cast<int>(t.steps.size() + 1)};
      row.model = active_model;
      t.steps.push_back(std::move(row));
      cur_step_idx = t.steps.size() - 1;
    }
    return {ti, *cur_step_idx};
  };

  auto extractTextPreview = [](const nlohmann::json& msg) -> std::wstring {
    if (!msg.is_object() || !msg.contains("content") || !msg["content"].is_array()) return {};
    for (const auto& b : msg["content"]) {
      if (b.is_object() && llm::jsonStrOr(b, "type") == "text") {
        const std::string text = llm::jsonStrOr(b, "text");
        if (!text.empty()) {
          return utf::utf8ToWide(utf::truncateUtf8Safe(text, 72, "…"));
        }
      }
    }
    return {};
  };

  for (const auto& ev : events) {
    if (!ev.data.is_object()) continue;

    if (ev.type == "request/header") {
      if (ev.data.contains("header") && ev.data["header"].is_object()) {
        const auto& hdr = ev.data["header"];
        const auto& cfg = (hdr.contains("config") && hdr["config"].is_object()) ? hdr["config"] : hdr;
        const std::string m = llm::jsonStrOr(cfg, "model");
        if (!m.empty()) {
          active_model = utf::utf8ToWide(m);
          if (cur_turn_idx.has_value() && cur_step_idx.has_value()) {
            auto& cur_s = table.turns[*cur_turn_idx].steps[*cur_step_idx];
            if (cur_s.model.empty()) cur_s.model = active_model;
          }
        }
      }
    } else if (ev.type == "turn/start") {
      const int tn = llm::jsonIntOr(ev.data, "turn", static_cast<int>(table.turns.size() + 1));
      table.turns.push_back(StatsTurnRow{tn});
      cur_turn_idx = table.turns.size() - 1;
      cur_step_idx.reset();
      turn_start_ms = ev.time_ms;
      step_start_ms = 0;
      step_has_ttft = false;
      pending_calls.clear();
    } else if (ev.type == "user/message") {
      // 仅采纳真实用户输入消息（过滤 runtime-context、提醒与子智能体系统注入）
      const nlohmann::json& msg =
          (ev.data.contains("message") && ev.data["message"].is_object()) ? ev.data["message"] : ev.data;
      std::string src_kind;
      if (msg.contains("source") && msg["source"].is_object()) {
        src_kind = llm::jsonStrOr(msg["source"], "kind");
      }
      if (!src_kind.empty() && src_kind != "user") continue;
      const size_t ti = ensureTurn(cur_turn_idx.has_value() ? table.turns[*cur_turn_idx].turn : 1);
      auto& t = table.turns[ti];
      if (t.prompt_preview.empty()) {
        t.prompt_preview = extractTextPreview(msg);
      }
    } else if (ev.type == "step/start") {
      const int fallback_sn =
          cur_turn_idx.has_value() ? static_cast<int>(table.turns[*cur_turn_idx].steps.size() + 1) : 1;
      const int sn = llm::jsonIntOr(ev.data, "step", fallback_sn);
      auto [ti, si] = ensureStep(sn);
      auto& s = table.turns[ti].steps[si];
      step_start_ms = ev.time_ms;
      step_has_ttft = false;
      const std::string m = llm::jsonStrOr(ev.data, "model");
      if (!m.empty()) {
        s.model = utf::utf8ToWide(m);
      } else if (s.model.empty() && !active_model.empty()) {
        s.model = active_model;
      }
    } else if (ev.type == "assistant/message" || ev.type == "assistant/attempt") {
      const int cur_sn = (cur_turn_idx.has_value() && cur_step_idx.has_value())
                             ? table.turns[*cur_turn_idx].steps[*cur_step_idx].step
                             : 1;
      auto [ti, si] = ensureStep(cur_sn);
      auto& s = table.turns[ti].steps[si];
      if (s.model.empty()) {
        const std::string m = llm::jsonStrOr(ev.data, "model");
        if (!m.empty()) s.model = utf::utf8ToWide(m);
        else if (!active_model.empty()) s.model = active_model;
      }
      // assistant/attempt 仅在产出真实首 Token 时记录 TTFT，避免空失败尝试污染后续重试步的真实统计
      if (step_start_ms > 0 && !step_has_ttft) {
        int64_t first_tok = llm::jsonInt64Or(ev.data, "firstTokenMs", -1);
        if (first_tok < 0 && ev.data.contains("stream")) {
          first_tok = llm::extractStreamFirstTokenMs(ev.data["stream"]);
        }
        if (first_tok > 0 && first_tok >= step_start_ms) {
          s.ttft_ms = first_tok - step_start_ms;
          step_has_ttft = true;
        } else if (ev.type == "assistant/message" && ev.time_ms > step_start_ms) {
          s.ttft_ms = ev.time_ms - step_start_ms;
          step_has_ttft = true;
        }
      }
      const nlohmann::json* u = nullptr;
      if (ev.data.contains("usage") && ev.data["usage"].is_object()) u = &ev.data["usage"];
      else if (ev.data.contains("message") && ev.data["message"].is_object() &&
               ev.data["message"].contains("usage") && ev.data["message"]["usage"].is_object()) {
        u = &ev.data["message"]["usage"];
      }
      if (u) {
        const int64_t in_t = llm::jsonInt64Or(*u, "inputTokens", llm::jsonInt64Or(*u, "input_tokens", 0));
        const int64_t cr_t = llm::jsonInt64Or(*u, "cacheReadTokens", llm::jsonInt64Or(*u, "cache_read_tokens", 0));
        const int64_t cw_t = llm::jsonInt64Or(*u, "cacheWriteTokens", llm::jsonInt64Or(*u, "cache_write_tokens", 0));
        const int64_t out_t = llm::jsonInt64Or(*u, "outputTokens", llm::jsonInt64Or(*u, "output_tokens", 0));
        const int64_t re_t = llm::jsonInt64Or(*u, "reasoningTokens", llm::jsonInt64Or(*u, "reasoning_tokens", 0));
        const int64_t tot = llm::jsonInt64Or(*u, "totalTokens", in_t + cr_t + cw_t + out_t);
        s.input_tokens += in_t;
        s.cache_read_tokens += cr_t;
        s.cache_write_tokens += cw_t;
        s.output_tokens += out_t;
        s.reasoning_tokens += re_t;
        s.total_tokens += tot;
      }
    } else if (ev.type == "tool/call") {
      const int cur_sn = (cur_turn_idx.has_value() && cur_step_idx.has_value())
                             ? table.turns[*cur_turn_idx].steps[*cur_step_idx].step
                             : 1;
      auto [ti, si] = ensureStep(cur_sn);
      auto& s = table.turns[ti].steps[si];
      StatsToolCallRow c;
      c.call_id = llm::jsonStrOr(ev.data, "callId");
      c.tool_name = llm::jsonStrOr(ev.data, "name", "tool");
      c.label = utf::utf8ToWide(c.tool_name);
      c.tone = classifyStatsToolTone(c.tool_name);
      const size_t ci = s.calls.size();
      s.calls.push_back(std::move(c));
      if (!s.calls[ci].call_id.empty()) {
        pending_calls[s.calls[ci].call_id] = {ev.time_ms, ti, si, ci};
      }
    } else if (ev.type == "tool/result") {
      std::string cid;
      bool is_err = false;
      if (ev.data.contains("message") && ev.data["message"].is_object()) {
        cid = llm::jsonStrOr(ev.data["message"], "toolCallId");
        is_err = llm::jsonBoolOr(ev.data["message"], "isError", false);
      }
      if (!cid.empty()) {
        if (auto it = pending_calls.find(cid); it != pending_calls.end()) {
          const auto& ref = it->second;
          if (ref.turn_idx < table.turns.size() &&
              ref.step_idx < table.turns[ref.turn_idx].steps.size() &&
              ref.call_idx < table.turns[ref.turn_idx].steps[ref.step_idx].calls.size()) {
            auto& call = table.turns[ref.turn_idx].steps[ref.step_idx].calls[ref.call_idx];
            call.duration_ms = std::max<int64_t>(0, ev.time_ms - ref.start_ms);
            call.is_error = is_err;
          }
          pending_calls.erase(it);
        }
      }
    } else if (ev.type == "step/end") {
      if (cur_turn_idx.has_value() && cur_step_idx.has_value() && step_start_ms > 0 && ev.time_ms >= step_start_ms) {
        table.turns[*cur_turn_idx].steps[*cur_step_idx].duration_ms = ev.time_ms - step_start_ms;
      }
    } else if (ev.type == "turn/end") {
      if (cur_turn_idx.has_value() && turn_start_ms > 0 && ev.time_ms >= turn_start_ms) {
        table.turns[*cur_turn_idx].duration_ms = ev.time_ms - turn_start_ms;
      }
    }
  }

  // 自底向上汇总每轮与整场会话指标
  table.total_turns = static_cast<int>(table.turns.size());
  for (auto& t : table.turns) {
    int64_t turn_step_dur = 0;
    for (const auto& s : t.steps) {
      ++table.total_steps;
      t.input_tokens += s.input_tokens;
      t.cache_read_tokens += s.cache_read_tokens;
      t.cache_write_tokens += s.cache_write_tokens;
      t.output_tokens += s.output_tokens;
      t.reasoning_tokens += s.reasoning_tokens;
      t.total_tokens += s.total_tokens;
      t.tool_call_count += static_cast<int>(s.calls.size());
      turn_step_dur += s.duration_ms;
      if (s.ttft_ms > 0) {
        if (t.ttft_ms == 0) t.ttft_ms = s.ttft_ms;
        ttft_sum += s.ttft_ms;
        ++ttft_count;
      }
    }
    if (t.duration_ms == 0) t.duration_ms = turn_step_dur;
    table.total_calls += t.tool_call_count;
    table.input_tokens += t.input_tokens;
    table.cache_read_tokens += t.cache_read_tokens;
    table.cache_write_tokens += t.cache_write_tokens;
    table.output_tokens += t.output_tokens;
    table.reasoning_tokens += t.reasoning_tokens;
    table.total_tokens += t.total_tokens;
    table.duration_ms += t.duration_ms;
  }
  table.avg_ttft_ms = ttft_count > 0 ? (ttft_sum / ttft_count) : 0;
  return table;
}

}  // namespace dsh::ui
