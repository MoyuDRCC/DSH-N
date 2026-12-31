#include "ui/model/session_projector.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/session_store.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <sstream>

#include "ui/model/session_projector_internal.h"

namespace dsh::ui {

ProjectedSessionView SessionViewProjector::finish() {
  // 离线历史日志中缺失 turn/end 的未闭合轮次（崩溃/强退现场）按中断态结算，保留半截流式输出并结算悬挂工具与 PTC 子调用
  if (!opts_.session_live) {
    ptc_agg_.settleAllRunning();
  }
  if (opts_.max_materialized_turns > 0) {
    const int final_cutoff = resolveWindowCutoffTurn();
    if (final_cutoff > window_min_turn_ && final_cutoff > 1) {
      pruneMaterializedBeforeTurn(final_cutoff);
    }
  }
  for (auto& [t_num, ta] : turns_) {
    if (window_min_turn_ > 1 && t_num < window_min_turn_) continue;
    const bool already_closed = turn_facts_[t_num].closed;
    const bool force_close = (!already_closed) && ((t_num < cur_turn_) || !opts_.session_live);
    if (force_close) {
      auto& tf = turn_facts_[t_num];
      tf.turn = t_num;
      tf.closed = true;
      if (ta.end_ms > 0) tf.end_ms = std::max(tf.end_ms, ta.end_ms);

      bool had_unfinished = false;
      if (pending_attempt_.active && pending_attempt_.turn == t_num) {
        flushPendingAttemptAsInterrupted(t_num, std::max(ta.last_seq, pending_attempt_.seq));
        had_unfinished = true;
      }
      for (auto& item : raw_items_) {
        if (item.turn != t_num) continue;
        if (item.kind == ChatDisplayItem::Kind::ToolCall && !item.tool_done) {
          item.tool_done = true;
          item.interrupted = true;
          if (item.duration_ms < 0) item.duration_ms = 0;
          ptc_agg_.settleParent(item.call_id);
          had_unfinished = true;
        } else if (item.kind == ChatDisplayItem::Kind::ModelRetry &&
                   (item.retry_state == ChatDisplayItem::RetryState::Scheduled ||
                    item.retry_state == ChatDisplayItem::RetryState::Started)) {
          item.retry_state = ChatDisplayItem::RetryState::Cancelled;
          had_unfinished = true;
        }
      }
      if (had_unfinished || ta.response_preview.empty()) {
        tf.aborted = true;
        ta.has_post_prose_block = true;
      }
    }
  }

  // 清理未闭合工具负耗时标记，并在归组前同步全部 PTC 子调用聚合统计
  for (const auto& [cid, idx] : call_to_item_idx_) {
    if (idx < raw_items_.size() &&
        (raw_items_[idx].tool_name == L"run_code" || raw_items_[idx].tool_name == L"cua_run_code")) {
      if (raw_items_[idx].tool_done || raw_items_[idx].interrupted) {
        ptc_agg_.settleParent(cid);
      }
      auto ait = call_raw_args_.find(cid);
      ptc_agg_.attachToRunCodeItem(
          cid, ait != call_raw_args_.end() ? ait->second : std::string{}, opts_.english, raw_items_[idx],
          opts_.tr);
    }
  }
  for (auto& item : raw_items_) {
    if (item.kind == ChatDisplayItem::Kind::ToolCall) {
      if (item.duration_ms < 0) item.duration_ms = 0;
      if (item.tool_has_plan_review) {
        item.collapsed = false;
      }
    }
  }
  // 清理已被取代的 compaction/start 占位项，并在离线会话中自动落定未闭合的压缩状态避免永久流光
  raw_items_.erase(
      std::remove_if(raw_items_.begin(), raw_items_.end(),
                     [](const ChatDisplayItem& it) {
                       return it.kind == ChatDisplayItem::Kind::Compaction && it.call_id == "__drop_compaction__";
                     }),
      raw_items_.end());
  if (!opts_.session_live) {
    for (auto& item : raw_items_) {
      if (item.kind == ChatDisplayItem::Kind::Compaction && !item.tool_done) {
        // 离线会话中未闭合的 compaction/start 属于中断/崩溃残留，按未完成错误态落定而非伪造成功
        item.tool_done = true;
        item.is_error = true;
        item.title = trText(opts_.tr, opts_.english, L"压缩未完成", L"Compaction incomplete");
      } else if (item.kind == ChatDisplayItem::Kind::ModelRetry) {
        if (item.retry_state == ChatDisplayItem::RetryState::Scheduled) {
          item.retry_state = ChatDisplayItem::RetryState::Cancelled;
        } else if (item.retry_state == ChatDisplayItem::RetryState::Started) {
          const auto fit = turn_facts_.find(item.turn);
          const bool failed = (fit != turn_facts_.end() && fit->second.failed);
          item.retry_state = failed ? ChatDisplayItem::RetryState::Failed : ChatDisplayItem::RetryState::Completed;
        }
      }
    }
  }
  for (auto& [t_num, ta] : turns_) {
    if (window_min_turn_ > 1 && t_num < window_min_turn_) continue;
    if (turn_facts_[t_num].closed && !ta.tail_emitted) {
      emitTurnTailIfNeeded(t_num, ta.last_seq, true);
    }
  }

  ProjectedSessionView out;
  out.turn_count = closed_turns_ > 0 ? std::max(closed_turns_, turn_count_) : turn_count_;
  out.step_count = closed_steps_ > 0 ? std::max(closed_steps_, step_count_) : step_count_;
  stats_.turns = out.turn_count;
  stats_.steps = out.step_count;
  out.stats = stats_;

  const int64_t billed_input = stats_.uncached_input_tokens + stats_.cache_read_tokens + stats_.cache_write_tokens;
  out.total_session_tokens = billed_input + stats_.output_tokens;
  if (billed_input > 0) {
    out.cache_hit_percent = static_cast<int>(
        std::min<int64_t>(100, (stats_.cache_read_tokens * 100 + billed_input / 2) / billed_input));
  }
  out.reported_context_window = reported_context_window_;
  if (min_time_ms_ < max_time_ms_) {
    out.session_duration_ms = max_time_ms_ - min_time_ms_;
  }
  if (opts_.session_live && turns_.contains(cur_turn_) && !turn_facts_[cur_turn_].closed) {
    out.active_turn_start_ms = turns_[cur_turn_].start_ms;
  }

  // 保留显式 durable session/title 完整文本（UI 侧负责单行省略），防止长标题分叉序号 (1) 被截断破坏去重
  const std::string& raw_title =
      !explicit_title_.empty() ? explicit_title_ : (!fallback_title_.empty() ? fallback_title_ : first_user_title_);
  if (!raw_title.empty()) {
    out.title = utf::utf8ToWide(raw_title);
  }

  // 全量投影下仅保留最后一条继承历史分隔线，避免多级分叉在窗口内出现多条重复分隔线
  if (!opts_.latest_inherited_seed_seq.has_value()) {
    size_t last_div_idx = SIZE_MAX;
    size_t div_count = 0;
    for (size_t i = 0; i < raw_items_.size(); ++i) {
      if (raw_items_[i].kind == ChatDisplayItem::Kind::Divider) {
        last_div_idx = i;
        ++div_count;
      }
    }
    if (div_count > 1) {
      std::vector<ChatDisplayItem> deduped;
      deduped.reserve(raw_items_.size() - (div_count - 1));
      for (size_t i = 0; i < raw_items_.size(); ++i) {
        if (raw_items_[i].kind == ChatDisplayItem::Kind::Divider && i != last_div_idx) continue;
        deduped.push_back(std::move(raw_items_[i]));
      }
      raw_items_ = std::move(deduped);
    }
  }

  // 执行两级过程分组与四档展示密度裁决
  ProcessGroupingOptions g_opts;
  g_opts.step_display_mode = opts_.step_display_mode;
  g_opts.step_collapse_timing = opts_.step_collapse_timing;
  g_opts.folded_replies = opts_.folded_replies;
  g_opts.english = opts_.english;
  g_opts.tr = opts_.tr;
  out.items = ProcessGrouper::buildGroupedChatStream(std::move(raw_items_), turn_facts_, max_human_turn_, g_opts);

  // 跳过流末尾的继承历史分隔线后判定末轮操作栏常显，确保刚分叉的新会话末轮按钮保持可见
  if (!opts_.session_live && !out.items.empty()) {
    auto it = out.items.rbegin();
    while (it != out.items.rend() && it->kind == ChatDisplayItem::Kind::Divider) ++it;
    if (it != out.items.rend() && it->kind == ChatDisplayItem::Kind::TurnTail) {
      it->is_final_turn = it->ends_with_response;
    }
  }

  // 构建全量 TurnNavigator 目录：窗口内轮次 loaded=true 指向精确锚点，窗口前被省略的历史轮次 loaded=false 供按需补加载
  struct AnchorSlot {
    size_t first_idx = SIZE_MAX;
    size_t opener_idx = SIZE_MAX;
  };
  std::map<int, AnchorSlot> anchors;
  for (size_t i = 0; i < out.items.size(); ++i) {
    const auto& it = out.items[i];
    if (it.turn <= 0) continue;
    auto& slot = anchors[it.turn];
    if (slot.first_idx == SIZE_MAX) slot.first_idx = i;
    if ((it.kind == ChatDisplayItem::Kind::User || it.kind == ChatDisplayItem::Kind::TurnTrigger) &&
        slot.opener_idx == SIZE_MAX) {
      slot.opener_idx = i;
    }
  }

  int first_loaded_turn = INT_MAX;
  int unloaded_turns = 0;
  for (const auto& [t_num, ta] : turns_) {
    if (t_num <= 0) continue;
    const auto ait = anchors.find(t_num);
    if (ait != anchors.end() && ait->second.first_idx != SIZE_MAX) {
      TurnNavItem nav;
      nav.turn = t_num;
      nav.anchor_item_index = (ait->second.opener_idx != SIZE_MAX) ? ait->second.opener_idx : ait->second.first_idx;
      nav.loaded = true;
      nav.running = turn_facts_.contains(t_num) ? !turn_facts_[t_num].closed : false;
      nav.prompt = utf::utf8ToWide(ta.prompt_preview);
      nav.response = utf::utf8ToWide(ta.response_preview);
      first_loaded_turn = std::min(first_loaded_turn, t_num);
      out.turn_nav_items.push_back(std::move(nav));
    } else if (window_min_turn_ > 1 && t_num < window_min_turn_ &&
               (ta.has_turn_opener || ta.has_assistant_activity || !ta.prompt_preview.empty() ||
                !ta.response_preview.empty())) {
      TurnNavItem nav;
      nav.turn = t_num;
      nav.anchor_item_index = 0;
      nav.loaded = false;
      nav.running = false;
      nav.prompt = utf::utf8ToWide(ta.prompt_preview);
      nav.response = utf::utf8ToWide(ta.response_preview);
      ++unloaded_turns;
      out.turn_nav_items.push_back(std::move(nav));
    }
  }
  out.unloaded_turn_count = unloaded_turns;
  out.loaded_from_turn = (first_loaded_turn == INT_MAX) ? 1 : first_loaded_turn;

  if (session_todos_.empty() && !ptc_agg_.latestTodos().empty()) {
    session_todos_ = ptc_agg_.latestTodos();
  }
  out.todos = std::move(session_todos_);
  out.spawned_subagents = std::move(spawned_subagents_);
  out.agent_team = agent::buildTeamProjection(team_state_);
  out.active_goal = active_goal_;

  // 统计当前活跃表面（排除被压缩遮蔽的区间）系统提示词、工具与对话消息 Token 估算
  if (!last_tools_json_.is_null()) {
    try {
      tools_tokens_est_ = static_cast<int64_t>((last_tools_json_.dump().size() + 3) / 4);
    } catch (...) {
    }
    last_tools_json_ = nullptr;
  }
  int64_t est_sys_bytes = 0;
  int64_t est_msg_bytes = 0;
  for (const auto& sp : surface_spans_) {
    if (sp.shadowed) continue;
    if (sp.is_system) est_sys_bytes += sp.bytes;
    else est_msg_bytes += sp.bytes;
  }
  out.context_breakdown.system_tokens = std::max<int64_t>(0, (est_sys_bytes + 3) / 4);
  out.context_breakdown.tools_tokens = tools_tokens_est_;
  out.context_breakdown.message_tokens = std::max<int64_t>(0, (est_msg_bytes + 3) / 4);
  out.estimated_context_tokens = last_reported_context_tokens_ > 0
                                     ? last_reported_context_tokens_
                                     : std::max<int64_t>(0, (est_sys_bytes + est_msg_bytes) / 4 + tools_tokens_est_);
  out.max_human_turn = max_human_turn_;
  out.continuable_error_seq = continuation_.ending_seq;
  out.feedback_by_msg_id = std::move(feedback_by_msg_id_);
  if (!compactions_.empty()) {
    out.compaction_shadows.reserve(compactions_.size());
    for (const auto& [cid, crec] : compactions_) {
      out.compaction_shadows.emplace(
          cid, CompactionShadowSeed{crec.shadowed_count, crec.shadowed_tokens, crec.manual});
    }
  }

  // 立即释放投影期临时工作表，避免在 finish() 返回与调用方接管期间产生双倍峰值常驻内存
  call_raw_args_.clear();
  call_diffs_.clear();
  call_metas_.clear();
  call_to_item_idx_.clear();
  cmd_to_item_idx_.clear();
  retry_to_item_idx_.clear();
  msg_id_to_turn_.clear();
  feedback_by_msg_id_.clear();
  summary_call_start_ms_.clear();
  turns_.clear();
  turn_facts_.clear();
  surface_spans_.clear();
  surface_spans_.shrink_to_fit();
  ptc_agg_.clear();

  out.items.shrink_to_fit();
  out.turn_nav_items.shrink_to_fit();
  if (opts_.include_trajectory) {
    out.trajectory_rows = traj_proj_.finish();
  }
  out.plugin_records = std::move(plugin_records_);
  out.environment_id = environment_id_;
  out.environment_cwd = environment_cwd_;
  out.followed_environment_id = followed_environment_id_;
  out.permission_preset = permission_preset_;
  out.recorded_preset = recorded_preset_;
  out.has_turn_start = has_turn_start_;
  out.has_request_header = has_request_header_;
  out.preset_selectable = (preset_commitment_ != compat::SessionPresetCommitment::Started);
  out.active_provider = active_provider_;
  out.active_model = active_model_;
  out.active_reasoning_effort = active_reasoning_effort_;
  out.plan_mode = plan_mode_;
  out.side_conversation_ids = std::move(side_conversation_ids_);
  return out;
}

}  // namespace dsh::ui
