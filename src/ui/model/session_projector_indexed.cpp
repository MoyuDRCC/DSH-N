#include "ui/model/session_projector.h"

#include "base/utf.h"
#include "compat/session_store.h"

#include <algorithm>
#include <unordered_map>

namespace dsh::ui {

namespace {

// 从 JSON 对象原文中零分配提取顶层指定键的原始值切片（用于跳过 request/header 巨型 tools 数组仅解析 config）
std::string_view extractJsonObjectMemberSlice(std::string_view obj_raw, std::string_view target_key) noexcept {
  const size_t n = obj_raw.size();
  size_t pos = 0;
  auto skipWs = [&]() {
    while (pos < n && (obj_raw[pos] == ' ' || obj_raw[pos] == '\t' || obj_raw[pos] == '\r' || obj_raw[pos] == '\n')) {
      ++pos;
    }
  };
  skipWs();
  if (pos >= n || obj_raw[pos] != '{') return {};
  ++pos;
  while (pos < n) {
    skipWs();
    if (pos >= n || obj_raw[pos] == '}') break;
    if (obj_raw[pos] != '"') break;
    const size_t key_start = ++pos;
    while (pos < n) {
      if (obj_raw[pos] == '\\') {
        pos += (pos + 1 < n) ? 2 : 1;
      } else if (obj_raw[pos] == '"') {
        break;
      } else {
        ++pos;
      }
    }
    if (pos >= n) break;
    const std::string_view key = obj_raw.substr(key_start, pos - key_start);
    ++pos;
    skipWs();
    if (pos >= n || obj_raw[pos] != ':') break;
    ++pos;
    skipWs();
    if (pos >= n) break;

    const size_t val_start = pos;
    if (obj_raw[pos] == '"') {
      ++pos;
      while (pos < n) {
        if (obj_raw[pos] == '\\') {
          pos += (pos + 1 < n) ? 2 : 1;
        } else if (obj_raw[pos] == '"') {
          ++pos;
          break;
        } else {
          ++pos;
        }
      }
    } else if (obj_raw[pos] == '{' || obj_raw[pos] == '[') {
      int depth = 0;
      bool in_str = false;
      while (pos < n) {
        const char c = obj_raw[pos++];
        if (in_str) {
          if (c == '\\' && pos < n) ++pos;
          else if (c == '"') in_str = false;
        } else {
          if (c == '"') in_str = true;
          else if (c == '{' || c == '[') ++depth;
          else if (c == '}' || c == ']') {
            if (--depth == 0) break;
          }
        }
      }
    } else {
      while (pos < n && obj_raw[pos] != ',' && obj_raw[pos] != '}' &&
             obj_raw[pos] != ' ' && obj_raw[pos] != '\t' && obj_raw[pos] != '\r' && obj_raw[pos] != '\n') {
        ++pos;
      }
    }
    const size_t val_end = std::min(pos, n);
    if (key == target_key) {
      return obj_raw.substr(val_start, val_end - val_start);
    }
    skipWs();
    if (pos < n && obj_raw[pos] == ',') {
      ++pos;
    } else {
      break;
    }
  }
  return {};
}

// 判断单条事件在摘要扫描期是否需要委托完整 feed()（仅覆盖体积占比极小的元数据/状态事件）
bool needsFullParseInSummary(std::string_view type, std::string_view data_raw) noexcept {
  if (type == "user/message" ||
      type == "session/title" ||
      type == "session/end-seed" ||
      type == "agent-preset/selected" ||
      type == "model/selection" ||
      type == "plan/mode" ||
      type == "request/context" ||
      type == "goal/change" ||
      type == "goal/update" ||
      type == agent::kGoalCriteriaEventType ||
      type == "team/mode" ||
      type == "team/task" ||
      type == "subagent/catalog" ||
      type == "subagent/spawn" ||
      type == "subagent/descriptor" ||
      type == "subagent/end" ||
      type == "feedback/message-put" ||
      type == "feedback/message-delete" ||
      type == "permission/preset" ||
      type == "sandbox/mode" ||
      type == "workspace-root/change" ||
      type == "compaction/start" ||
      type == "compaction/summary" ||
      type == "compaction/end" ||
      type == "action-cards/decision" ||
      compat::isPluginRecordType(type)) {
    return true;
  }
  if ((type == "turn/start" && data_raw.find("\"trigger\"") != std::string_view::npos) ||
      (type == "turn/end" && data_raw.find("\"reason\"") != std::string_view::npos)) {
    return true;
  }
  if ((type == "tool/ptc-dispatch" || type == "tool/ptc-dispatch-start") &&
      (data_raw.find("todo_write") != std::string_view::npos ||
       data_raw.find("update_todos") != std::string_view::npos)) {
    return true;
  }
  return false;
}

}  // namespace

void SessionViewProjector::applyTodoArgsJson(std::string_view raw_args_json) {
  if (raw_args_json.empty()) return;
  try {
    auto a = nlohmann::json::parse(raw_args_json);
    if (!a.is_object() || !a.contains("todos") || !a["todos"].is_array()) return;
    session_todos_.clear();
    for (const auto& td : a["todos"]) {
      if (!td.is_object()) continue;
      session_todos_.push_back(TodoItemView{
          utf::utf8ToWide(safeJsonStr(td, "content")),
          utf::utf8ToWide(safeJsonStr(td, "status", "pending")),
      });
    }
  } catch (...) {
  }
}

void SessionViewProjector::accumulateUsageSummary(int turn_num,
                                                  int step_num,
                                                  int64_t in_t,
                                                  int64_t cr_t,
                                                  int64_t cw_t,
                                                  int64_t out_t,
                                                  int64_t rs_t) {
  if (last_step_usage_.valid && last_step_usage_.turn == turn_num && last_step_usage_.step == step_num) {
    stats_.uncached_input_tokens -= last_step_usage_.uncached_in;
    stats_.cache_read_tokens -= last_step_usage_.cache_read;
    stats_.cache_write_tokens -= last_step_usage_.cache_write;
    stats_.output_tokens -= last_step_usage_.output;
  }
  stats_.uncached_input_tokens += in_t;
  stats_.cache_read_tokens += cr_t;
  stats_.cache_write_tokens += cw_t;
  stats_.output_tokens += out_t;
  last_step_usage_ = {true, turn_num, step_num, in_t, cr_t, cw_t, out_t, rs_t};
  last_reported_context_tokens_ = in_t + cr_t + cw_t;
}

void SessionViewProjector::feedSummaryEnvelope(const compat::SessionEventEnvelope& env,
                                               std::string_view raw_line,
                                               int source_version) {
  if (env.time_ms > 0) {
    min_time_ms_ = std::min(min_time_ms_, env.time_ms);
    max_time_ms_ = std::max(max_time_ms_, env.time_ms);
  }

  // 小体积元数据事件或降级回退行直接复用主投影器逻辑，确保单一事实来源且不堆积 raw_items_
  if (env.needs_full_parse || needsFullParseInSummary(env.type, env.data_raw)) {
    auto parsed = compat::SessionStore::parseEventLine(raw_line, source_version);
    if (!parsed) return;
    parsed.value().seq = env.seq;
    const size_t prev_raw = raw_items_.size();
    feed(parsed.value());
    if (raw_items_.size() > prev_raw) {
      raw_items_.resize(prev_raw);
    }
    return;
  }

  if (env.type == "turn/start") {
    has_turn_start_ = true;
    continuation_.onTurnStart();
    if (preset_commitment_ == compat::SessionPresetCommitment::Recorded) {
      preset_commitment_ = compat::SessionPresetCommitment::Started;
    }
    in_turn_ = true;
    cur_turn_ = env.has_data_turn ? env.data_turn : (turn_count_ + 1);
    cur_step_ = 1;
    ++turn_count_;
    auto& ta = turns_[cur_turn_];
    ta.start_seq = env.seq;
    ta.last_seq = env.seq;
    ta.start_ms = env.time_ms;
    auto& tf = turn_facts_[cur_turn_];
    tf.turn = cur_turn_;
    tf.start_ms = env.time_ms;
    return;
  }

  if (env.type == "step/start") {
    ++step_count_;
    continuation_.onStepOrAssistantMessage();
    if (env.has_data_turn) cur_turn_ = env.data_turn;
    if (env.has_data_step) cur_step_ = env.data_step;
    open_step_ = {true, cur_turn_, cur_step_, env.time_ms, -1, active_provider_, active_model_};
    turns_[cur_turn_].last_seq = std::max(turns_[cur_turn_].last_seq, env.seq);
    return;
  }

  if (env.type == "step/end") {
    const int t = env.has_data_turn ? env.data_turn : cur_turn_;
    if (t != last_closed_turn_) {
      ++closed_turns_;
      last_closed_turn_ = t;
    }
    ++closed_steps_;
    open_step_.active = false;
    turns_[cur_turn_].last_seq = std::max(turns_[cur_turn_].last_seq, env.seq);
    return;
  }

  if (env.type == "turn/end") {
    in_turn_ = false;
    continuation_.onTurnEnd(env.seq, {}, {});
    const int t = env.has_data_turn ? env.data_turn : cur_turn_;
    turns_[t].end_ms = std::max(turns_[t].end_ms, env.time_ms);
    turns_[t].last_seq = std::max(turns_[t].last_seq, env.seq);
    auto& tf = turn_facts_[t];
    tf.turn = t;
    tf.closed = true;
    tf.end_ms = std::max(tf.end_ms, env.time_ms);
    return;
  }

  turns_[cur_turn_].last_seq = std::max(turns_[cur_turn_].last_seq, env.seq);

  // 非 user/message 的 surface 事件统一按 data 原始字节长维护上下文账本（零 JSON 解析）
  if (compat::isSurfaceEventType(env.type)) {
    compat::SurfaceOp sop;
    if (env.surface_is_replace) {
      sop = compat::SurfaceReplace{env.replace_start_seq, env.replace_end_seq};
    } else if (env.surface_is_append || (!env.has_surface_op && source_version < compat::kSessionFormatVersion)) {
      sop = true;
    }
    applySurfaceLedger(env.type, env.seq, static_cast<int64_t>(env.data_raw.size()), sop, {}, {});
  }

  if (env.type == "system/message") {
    seen_initial_system_prompt_ = true;
    return;
  }

  if (env.type == "request/header") {
    has_request_header_ = true;
    const size_t tools_bytes = compat::SessionStore::peekRequestHeaderToolsBytes(env.data_raw);
    if (tools_bytes > 0) {
      tools_tokens_est_ = static_cast<int64_t>((tools_bytes + 3u) / 4u);
    }
    // 仅切片解析轻量 header.config（跳过庞大 tools 数组），确保冷读索引扫描也能完整恢复模型与思考强度
    const std::string_view header_raw = extractJsonObjectMemberSlice(env.data_raw, "header");
    if (!header_raw.empty() && header_raw.front() == '{') {
      const std::string_view config_raw = extractJsonObjectMemberSlice(header_raw, "config");
      if (!config_raw.empty() && config_raw.front() == '{') {
        try {
          const auto cfg = nlohmann::json::parse(config_raw);
          if (cfg.is_object()) {
            if (cfg.contains("provider") && cfg["provider"].is_string()) {
              active_provider_ = cfg["provider"].get<std::string>();
            }
            if (cfg.contains("model") && cfg["model"].is_string()) {
              active_model_ = cfg["model"].get<std::string>();
            }
            if (cfg.contains("reasoningEffort")) {
              if (cfg["reasoningEffort"].is_string()) {
                active_reasoning_effort_ = cfg["reasoningEffort"].get<std::string>();
              } else if (cfg["reasoningEffort"].is_null()) {
                active_reasoning_effort_.clear();
              }
            } else {
              active_reasoning_effort_.clear();
            }
          }
        } catch (...) {
        }
      } else {
        auto decodeJsonStr = [](std::string_view slice, std::string& dst) {
          if (slice.size() >= 2 && slice.front() == '"' && slice.back() == '"') {
            try {
              dst = nlohmann::json::parse(slice).get<std::string>();
            } catch (...) {
            }
          }
        };
        decodeJsonStr(extractJsonObjectMemberSlice(header_raw, "provider"), active_provider_);
        decodeJsonStr(extractJsonObjectMemberSlice(header_raw, "model"), active_model_);
        const std::string_view eff_raw = extractJsonObjectMemberSlice(header_raw, "reasoningEffort");
        if (eff_raw == "null") {
          active_reasoning_effort_.clear();
        } else {
          decodeJsonStr(eff_raw, active_reasoning_effort_);
        }
      }
      open_step_.provider = active_provider_;
      open_step_.model = active_model_;
    }
    return;
  }

  if (env.type == "llm/retry-started") {
    const int t = env.has_data_turn ? env.data_turn : cur_turn_;
    const int s = env.has_data_step ? env.data_step : cur_step_;
    if (last_step_usage_.valid && last_step_usage_.turn == t && last_step_usage_.step == s) {
      last_step_usage_.valid = false;
    }
    return;
  }

  if (env.type == "tool/call") {
    turns_[cur_turn_].has_process_evidence = true;
    const auto cid = compat::SessionStore::peekJsonStringField(env.data_raw, "callId", "toolCallId");
    if (!cid.empty() && env.time_ms > 0) {
      summary_call_start_ms_.emplace(std::string(cid), env.time_ms);
    }
    if (env.data_raw.find("todo_write") != std::string_view::npos ||
        env.data_raw.find("update_todos") != std::string_view::npos) {
      auto parsed = compat::SessionStore::parseEventLine(raw_line, source_version);
      if (parsed && parsed.value().data.is_object()) {
        const auto& d = parsed.value().data;
        const std::string tname = safeJsonStr(d, "name");
        if ((tname == "todo_write" || tname == "update_todos") && d.contains("arguments")) {
          const std::string args =
              d["arguments"].is_string()
                  ? d["arguments"].get<std::string>()
                  : d["arguments"].dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
          applyTodoArgsJson(args);
        }
      }
    }
    return;
  }

  if (env.type == "tool/result") {
    const auto cid = compat::SessionStore::peekJsonStringField(env.data_raw, "toolCallId", "callId");
    if (!cid.empty() && env.time_ms > 0) {
      if (auto it = summary_call_start_ms_.find(std::string(cid)); it != summary_call_start_ms_.end()) {
        stats_.tool_ms += std::max<int64_t>(0, env.time_ms - it->second);
        summary_call_start_ms_.erase(it);
      }
    }
    return;
  }

  if (env.type == "assistant/attempt") {
    continuation_.onAssistantAttempt();
    compat::AssistantLightSummary sum;
    compat::SessionStore::extractAssistantLightSummary(env.data_raw, sum);
    const int turn_num = sum.has_turn ? sum.turn : cur_turn_;
    const int step_num = sum.has_step ? sum.step : cur_step_;
    if (sum.has_usage) {
      accumulateUsageSummary(turn_num, step_num,
                             sum.input_tokens, sum.cache_read_tokens, sum.cache_write_tokens,
                             sum.output_tokens, sum.reasoning_tokens);
    }
    if (open_step_.active && open_step_.turn == turn_num && open_step_.step == step_num &&
        open_step_.first_token_ms <= 0 && sum.first_token_ms > 0) {
      open_step_.first_token_ms = sum.first_token_ms;
    }
    return;
  }

  if (env.type == "assistant/message") {
    continuation_.onStepOrAssistantMessage();
    compat::AssistantLightSummary sum;
    compat::SessionStore::extractAssistantLightSummary(env.data_raw, sum);
    if (sum.has_turn) cur_turn_ = sum.turn;
    const int turn_num = cur_turn_;
    const int step_num = sum.has_step ? sum.step : cur_step_;
    int64_t step_out_tokens = -1;

    if (sum.has_usage) {
      step_out_tokens = sum.output_tokens;
      accumulateUsageSummary(turn_num, step_num,
                             sum.input_tokens, sum.cache_read_tokens, sum.cache_write_tokens,
                             sum.output_tokens, sum.reasoning_tokens);
    }

    if (open_step_.active && open_step_.turn == turn_num && open_step_.step == step_num) {
      if (env.time_ms > 0 && open_step_.start_ms > 0) {
        stats_.llm_ms += std::max<int64_t>(0, env.time_ms - open_step_.start_ms);
      }
      const int64_t first_tok = (open_step_.first_token_ms > 0) ? open_step_.first_token_ms : sum.first_token_ms;
      if (first_tok > 0) {
        if (open_step_.start_ms > 0) {
          stats_.ttft_ms += std::max<int64_t>(0, first_tok - open_step_.start_ms);
          ++stats_.ttft_steps;
        }
        if (step_out_tokens >= 0 && env.time_ms >= first_tok) {
          stats_.decode_ms += (env.time_ms - first_tok);
          stats_.decode_tokens += step_out_tokens;
        }
      }
      open_step_.active = false;
    }

    if (env.time_ms > 0) {
      turns_[turn_num].end_ms = std::max(turns_[turn_num].end_ms, env.time_ms);
    }
    turns_[turn_num].has_assistant_activity = true;
    if (!sum.msg_id.empty()) {
      turns_[turn_num].last_assistant_msg_id = sum.msg_id;
      msg_id_to_turn_[sum.msg_id] = turn_num;
      if (auto fit = feedback_by_msg_id_.find(sum.msg_id); fit != feedback_by_msg_id_.end()) {
        turns_[turn_num].feedback = fit->second;
      }
    }
    if (!sum.last_text_utf8.empty()) {
      turns_[turn_num].has_asst_reply = true;
      const std::string prev = collapsePreviewUtf8(sum.last_text_utf8, 120);
      if (!prev.empty()) turns_[turn_num].response_preview = prev;
    }
    for (const auto& todo_args : sum.todo_tool_args_json) {
      applyTodoArgsJson(todo_args);
    }
    return;
  }

  if (env.type == "todo/write" || env.type == "todo/update") {
    applyTodoArgsJson(env.data_raw);
    return;
  }
  if (env.type == "environment/change") {
    try {
      const auto data = nlohmann::json::parse(env.data_raw);
      if (data.is_object() && data.contains("id") && data["id"].is_string()) {
        followed_environment_id_ = data["id"].get<std::string>();
      }
    } catch (const std::exception&) {
      // 解析失败的行由正式读取路径报告；轻量摘要不应中断全会话索引。
    }
    return;
  }
}

Result<SessionViewProjector::IndexedLoadResult> SessionViewProjector::projectIndexedLogFile(
    const compat::SessionStore& store,
    const std::filesystem::path& log_path,
    Options opts,
    const std::function<bool()>& should_cancel) {
  // 全量展开或轨迹页直接走单遍完整投影，同时产出 SessionLogIndex 供后续按轮随机访问
  if (opts.max_materialized_turns <= 0 || opts.include_trajectory) {
    SessionViewProjector full_proj(opts);
    auto idx_res = store.scanSessionIndexed(
        log_path, [&](const compat::SessionEventEnvelope& env, std::string_view raw_line,
                      uint32_t, int src_ver) -> bool {
          if (should_cancel && should_cancel()) return false;
          auto parsed = compat::SessionStore::parseEventLine(raw_line, src_ver);
          if (!parsed) return true;
          parsed.value().seq = env.seq;
          full_proj.feed(parsed.value());
          return true;
        });
    if (!idx_res) return idx_res.error();
    auto index = std::move(idx_res.value());
    ProjectedSessionView full_view = full_proj.finish();
    if (index->header.agent_preset.has_value() && !index->header.agent_preset->empty()) {
      if (full_view.recorded_preset.empty()) {
        full_view.recorded_preset = *index->header.agent_preset;
      }
      if (full_view.turn_count > 0) {
        full_view.preset_selectable = false;
      }
    }
    if (opts.session_origin.empty() && compat::isRewindOrigin(index->header.origin)) {
      full_view.items.erase(
          std::remove_if(full_view.items.begin(), full_view.items.end(),
                         [](const ChatDisplayItem& it) { return it.kind == ChatDisplayItem::Kind::Divider; }),
          full_view.items.end());
    }
    return IndexedLoadResult{std::move(full_view), std::move(index)};
  }

  // 常规历史打开：单遍快扫建全量索引与摘要（零原始行拷贝），扫完后直接按帧索引精准解码自适应尾窗
  Options summary_opts = opts;
  summary_opts.max_materialized_turns = 0;
  summary_opts.include_trajectory = false;
  SessionViewProjector summary_proj(summary_opts);

  auto idx_res = store.scanSessionIndexed(
      log_path, [&](const compat::SessionEventEnvelope& env, std::string_view raw_line,
                    uint32_t, int src_ver) -> bool {
        if (should_cancel && should_cancel()) return false;
        summary_proj.feedSummaryEnvelope(env, raw_line, src_ver);
        return true;
      });
  if (!idx_res) return idx_res.error();
  auto index = std::move(idx_res.value());

  // 标记为全摘要无物化态，使 finish() 直接输出全部轮次的 TurnNavItem 摘要与全量压缩遮蔽种子
  summary_proj.window_min_turn_ = INT_MAX;
  ProjectedSessionView summary_view = summary_proj.finish();
  if (index->header.agent_preset.has_value() && !index->header.agent_preset->empty()) {
    if (summary_view.recorded_preset.empty()) {
      summary_view.recorded_preset = *index->header.agent_preset;
    }
    if (summary_view.turn_count > 0) {
      summary_view.preset_selectable = false;
    }
  }

  // 基于 index->turns 倒序计算自适应尾窗起止轮次（最少 min 轮，短对话扩至最多 short_max 轮，重型轮受字节/事件预算约束）
  int tail_from_turn = 1;
  int tail_to_turn = 0;
  uint64_t tail_start_seq = 0;
  if (!index->turns.empty()) {
    tail_to_turn = index->turns.back().turn;
    tail_from_turn = tail_to_turn;
    tail_start_seq = index->turns.back().start_seq;

    const size_t min_keep = static_cast<size_t>(std::max(1, opts.min_materialized_turns));
    const size_t normal_max = static_cast<size_t>(std::max(opts.min_materialized_turns, opts.max_materialized_turns));
    const size_t short_max = static_cast<size_t>(std::max<int>(static_cast<int>(normal_max), opts.short_session_max_turns));
    size_t acc_turns = 1;
    size_t acc_bytes = index->turns.back().raw_bytes;
    size_t acc_events = index->turns.back().event_count;

    for (size_t i = index->turns.size() - 1; i > 0; --i) {
      const auto& prev = index->turns[i - 1];
      const size_t next_turns = acc_turns + 1;
      const size_t next_bytes = acc_bytes + prev.raw_bytes;
      const size_t next_events = acc_events + prev.event_count;
      if (next_turns > min_keep) {
        if (next_turns > short_max) break;
        if (next_turns > normal_max && next_bytes > 256u * 1024u) break;
        if (next_bytes > opts.tail_raw_byte_budget || next_events > opts.tail_event_budget) break;
      }
      tail_from_turn = prev.turn;
      tail_start_seq = prev.start_seq;
      acc_turns = next_turns;
      acc_bytes = next_bytes;
      acc_events = next_events;
    }
  }

  Options tail_opts = opts;
  tail_opts.max_materialized_turns = 0;
  tail_opts.include_trajectory = false;
  tail_opts.forced_max_human_turn = summary_view.max_human_turn;
  tail_opts.preset_feedback_by_msg_id = &summary_view.feedback_by_msg_id;
  tail_opts.preset_compaction_shadows = &summary_view.compaction_shadows;
  tail_opts.skip_initial_system_prompt = (tail_start_seq > 0);
  if (tail_opts.session_origin.empty() && index->header.origin.has_value()) {
    tail_opts.session_origin = *index->header.origin;
  }
  if (tail_opts.initial_header_preset.empty() && index->header.agent_preset.has_value()) {
    tail_opts.initial_header_preset = *index->header.agent_preset;
  }
  tail_opts.latest_inherited_seed_seq = index->latest_inherited_seed_seq;

  SessionViewProjector tail_proj(tail_opts);

  if (tail_to_turn >= tail_from_turn && !index->turns.empty()) {
    auto r = store.readSessionTurnRange(*index, tail_from_turn, tail_to_turn, [&](compat::SessionEvent&& ev) {
      if (should_cancel && should_cancel()) return false;
      tail_proj.feed(ev);
      return true;
    });
    if (!r) return r.error();
    if (should_cancel && should_cancel()) {
      return Error::make(ErrorDomain::Cancelled, "SESSION_LOAD_SUPERSEDED", "Session load superseded");
    }
  } else if (index->event_count > 0) {
    // 尚无 turn/start 的无轮次会话（如仅含命令或继承分隔线）：回退小文件全量扫描
    auto r = store.scanSession(log_path, [&](compat::SessionEvent&& ev) {
      if (should_cancel && should_cancel()) return false;
      tail_proj.feed(ev);
      return true;
    });
    if (!r) return r.error();
  }

  ProjectedSessionView tail_view = tail_proj.finish();

  // 将尾窗展示节点与精确锚点合并到全会话摘要视图中
  summary_view.items = std::move(tail_view.items);
  summary_view.has_turn_start = summary_view.has_turn_start || tail_view.has_turn_start;
  summary_view.has_request_header = summary_view.has_request_header || tail_view.has_request_header;
  summary_view.active_turn_start_ms = tail_view.active_turn_start_ms;
  summary_view.continuable_error_seq = tail_view.continuable_error_seq;
  if (summary_view.title.empty() && !tail_view.title.empty()) {
    summary_view.title = tail_view.title;
  }

  std::unordered_map<int, const TurnNavItem*> loaded_nav_by_turn;
  loaded_nav_by_turn.reserve(tail_view.turn_nav_items.size());
  for (const auto& tnav : tail_view.turn_nav_items) {
    loaded_nav_by_turn.emplace(tnav.turn, &tnav);
  }

  int first_loaded_turn = INT_MAX;
  int unloaded_turns = 0;
  for (auto& nav : summary_view.turn_nav_items) {
    if (auto it = loaded_nav_by_turn.find(nav.turn); it != loaded_nav_by_turn.end()) {
      nav.loaded = true;
      nav.anchor_item_index = it->second->anchor_item_index;
      nav.running = it->second->running;
      if (nav.prompt.empty()) nav.prompt = it->second->prompt;
      if (nav.response.empty()) nav.response = it->second->response;
      first_loaded_turn = std::min(first_loaded_turn, nav.turn);
    } else {
      nav.loaded = false;
      nav.anchor_item_index = 0;
      nav.running = false;
      ++unloaded_turns;
    }
  }
  if (summary_view.turn_nav_items.empty() && !tail_view.turn_nav_items.empty()) {
    summary_view.turn_nav_items = std::move(tail_view.turn_nav_items);
    first_loaded_turn = summary_view.turn_nav_items.front().turn;
    unloaded_turns = 0;
  }

  summary_view.loaded_from_turn = (first_loaded_turn == INT_MAX) ? 1 : first_loaded_turn;
  summary_view.unloaded_turn_count = unloaded_turns;
  return IndexedLoadResult{std::move(summary_view), std::move(index)};
}

Result<SessionViewProjector::TurnRangeSlice> SessionViewProjector::projectTurnRangeFromIndex(
    const compat::SessionStore& store,
    const compat::SessionLogIndex& index,
    int from_turn,
    int to_turn,
    Options opts) {
  if (from_turn > to_turn) {
    return TurnRangeSlice{};
  }
  opts.max_materialized_turns = 0;
  opts.include_trajectory = false;
  opts.session_live = false;
  opts.skip_initial_system_prompt = (from_turn > 1);
  opts.latest_inherited_seed_seq = index.latest_inherited_seed_seq;

  SessionViewProjector range_proj(opts);
  auto res = store.readSessionTurnRange(index, from_turn, to_turn, [&](compat::SessionEvent&& ev) {
    range_proj.feed(ev);
    return true;
  });
  if (!res) return res.error();

  ProjectedSessionView view = range_proj.finish();
  // 向后翻页未到达真正末轮时，跳过末尾 Divider 清除前页末轮的 is_final_turn 标记
  if (!index.turns.empty() && to_turn < index.turns.back().turn && !view.items.empty()) {
    auto it = view.items.rbegin();
    while (it != view.items.rend() && it->kind == ChatDisplayItem::Kind::Divider) ++it;
    if (it != view.items.rend() && it->kind == ChatDisplayItem::Kind::TurnTail) {
      it->is_final_turn = false;
    }
  }

  TurnRangeSlice slice;
  slice.items = std::move(view.items);
  for (const auto& nav : view.turn_nav_items) {
    if (nav.loaded) {
      slice.turn_anchor_offsets[nav.turn] = nav.anchor_item_index;
    }
  }
  return slice;
}

}  // namespace dsh::ui
