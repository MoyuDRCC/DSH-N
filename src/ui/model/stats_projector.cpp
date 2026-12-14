#include "ui/model/stats_projector.h"

#include "base/utf.h"
#include "llm/types.h"

#include <algorithm>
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
  StatsTurnRow* cur_turn = nullptr;
  StatsStepRow* cur_step = nullptr;
  int64_t turn_start_ms = 0;
  int64_t step_start_ms = 0;
  bool step_has_ttft = false;
  int64_t ttft_sum = 0;
  int ttft_count = 0;
  std::unordered_map<std::string, std::pair<int64_t, StatsToolCallRow*>> pending_calls;

  auto ensureTurn = [&](int tnum) -> StatsTurnRow& {
    if (!cur_turn || (tnum > 0 && cur_turn->turn != tnum)) {
      table.turns.push_back(StatsTurnRow{tnum > 0 ? tnum : static_cast<int>(table.turns.size() + 1)});
      cur_turn = &table.turns.back();
      cur_step = nullptr;
    }
    return *cur_turn;
  };

  auto ensureStep = [&](int snum) -> StatsStepRow& {
    auto& t = ensureTurn(cur_turn ? cur_turn->turn : 1);
    if (!cur_step || (snum > 0 && cur_step->step != snum)) {
      t.steps.push_back(StatsStepRow{snum > 0 ? snum : static_cast<int>(t.steps.size() + 1)});
      cur_step = &t.steps.back();
    }
    return *cur_step;
  };

  for (const auto& ev : events) {
    if (!ev.data.is_object()) continue;

    if (ev.type == "turn/start") {
      const int tn = ev.data.value("turn", static_cast<int>(table.turns.size() + 1));
      table.turns.push_back(StatsTurnRow{tn});
      cur_turn = &table.turns.back();
      cur_step = nullptr;
      turn_start_ms = ev.time_ms;
      step_start_ms = 0;
      step_has_ttft = false;
      pending_calls.clear();
    } else if (ev.type == "user/message") {
      auto& t = ensureTurn(cur_turn ? cur_turn->turn : 1);
      if (t.prompt_preview.empty() && ev.data.contains("message") && ev.data["message"].is_object()) {
        const auto& msg = ev.data["message"];
        if (msg.contains("content") && msg["content"].is_array()) {
          for (const auto& b : msg["content"]) {
            if (b.is_object() && b.value("type", std::string{}) == "text" && b.contains("text") && b["text"].is_string()) {
              t.prompt_preview = utf::utf8ToWide(utf::truncateUtf8Safe(b["text"].get<std::string>(), 72, "…"));
              break;
            }
          }
        }
      }
    } else if (ev.type == "step/start") {
      const int sn = ev.data.value("step", cur_turn ? static_cast<int>(cur_turn->steps.size() + 1) : 1);
      auto& s = ensureStep(sn);
      step_start_ms = ev.time_ms;
      step_has_ttft = false;
      if (ev.data.contains("model") && ev.data["model"].is_string()) {
        s.model = utf::utf8ToWide(ev.data["model"].get<std::string>());
      }
    } else if (ev.type == "assistant/message" || ev.type == "assistant/attempt") {
      auto& s = ensureStep(cur_step ? cur_step->step : 1);
      if (s.model.empty() && ev.data.contains("model") && ev.data["model"].is_string()) {
        s.model = utf::utf8ToWide(ev.data["model"].get<std::string>());
      }
      // assistant/attempt 仅在产出真实首 Token 时记录 TTFT，避免空失败尝试污染后续重试步的真实统计
      if (step_start_ms > 0 && !step_has_ttft) {
        int64_t first_tok = -1;
        if (ev.data.contains("firstTokenMs") && ev.data["firstTokenMs"].is_number_integer()) {
          first_tok = ev.data["firstTokenMs"].get<int64_t>();
        }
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
        const int64_t in_t = u->value("inputTokens", u->value("input_tokens", int64_t{0}));
        const int64_t cr_t = u->value("cacheReadTokens", u->value("cache_read_tokens", int64_t{0}));
        const int64_t cw_t = u->value("cacheWriteTokens", u->value("cache_write_tokens", int64_t{0}));
        const int64_t out_t = u->value("outputTokens", u->value("output_tokens", int64_t{0}));
        const int64_t re_t = u->value("reasoningTokens", u->value("reasoning_tokens", int64_t{0}));
        const int64_t tot = u->value("totalTokens", in_t + cr_t + cw_t + out_t);
        s.input_tokens += in_t;
        s.cache_read_tokens += cr_t;
        s.cache_write_tokens += cw_t;
        s.output_tokens += out_t;
        s.reasoning_tokens += re_t;
        s.total_tokens += tot;
      }
    } else if (ev.type == "tool/call") {
      auto& s = ensureStep(cur_step ? cur_step->step : 1);
      StatsToolCallRow c;
      c.call_id = ev.data.value("callId", std::string{});
      c.tool_name = ev.data.value("name", std::string{"tool"});
      c.label = utf::utf8ToWide(c.tool_name);
      c.tone = classifyStatsToolTone(c.tool_name);
      s.calls.push_back(std::move(c));
      if (!s.calls.back().call_id.empty()) {
        pending_calls[s.calls.back().call_id] = {ev.time_ms, &s.calls.back()};
      }
    } else if (ev.type == "tool/result") {
      std::string cid;
      bool is_err = false;
      if (ev.data.contains("message") && ev.data["message"].is_object()) {
        cid = ev.data["message"].value("toolCallId", std::string{});
        is_err = ev.data["message"].value("isError", false);
      }
      if (!cid.empty()) {
        if (auto it = pending_calls.find(cid); it != pending_calls.end()) {
          if (it->second.second) {
            it->second.second->duration_ms = std::max<int64_t>(0, ev.time_ms - it->second.first);
            it->second.second->is_error = is_err;
          }
          pending_calls.erase(it);
        }
      }
    } else if (ev.type == "step/end") {
      if (cur_step && step_start_ms > 0 && ev.time_ms >= step_start_ms) {
        cur_step->duration_ms = ev.time_ms - step_start_ms;
      }
    } else if (ev.type == "turn/end") {
      if (cur_turn && turn_start_ms > 0 && ev.time_ms >= turn_start_ms) {
        cur_turn->duration_ms = ev.time_ms - turn_start_ms;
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
