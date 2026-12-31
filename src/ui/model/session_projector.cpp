#include "ui/model/session_projector.h"
#include "ui/model/session_projector_internal.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/session_store.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <sstream>

namespace dsh::ui {

std::string collapsePreviewUtf8(std::string_view src, size_t max_codepoints) {
  if (src.empty() || max_codepoints == 0) return {};
  const size_t raw_cap = max_codepoints * 8 + 64;
  const bool clipped_input = src.size() > raw_cap;
  const std::string bounded = clipped_input ? utf::capUtf8Prefix(src, raw_cap) : std::string{};
  const std::string_view safe_src = clipped_input ? std::string_view(bounded) : src;

  std::string norm;
  norm.reserve(std::min<size_t>(safe_src.size(), max_codepoints * 4 + 8));
  bool prev_space = true;
  for (unsigned char c : safe_src) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      if (!prev_space) {
        norm.push_back(' ');
        prev_space = true;
      }
    } else {
      norm.push_back(static_cast<char>(c));
      prev_space = false;
    }
  }
  while (!norm.empty() && norm.back() == ' ') norm.pop_back();
  if (norm.empty()) return {};

  size_t cps = 0;
  size_t cut_byte = norm.size();
  const size_t keep_cps = max_codepoints > 1 ? (max_codepoints - 1) : 1;
  for (size_t i = 0; i < norm.size(); ++i) {
    if ((static_cast<unsigned char>(norm[i]) & 0xC0u) != 0x80u) {
      if (cps == keep_cps && cut_byte == norm.size()) cut_byte = i;
      ++cps;
    }
  }
  if (cps > max_codepoints - 1) {
    std::string out = norm.substr(0, cut_byte);
    while (!out.empty() && out.back() == ' ') out.pop_back();
    out += "…";
    return out;
  }
  if (clipped_input) norm += "…";
  return norm;
}

std::string stripWorkspacePrefixUtf8(std::string_view path, std::string_view ws_utf8) {
  std::string norm_p(path);
  for (char& c : norm_p) {
    if (c == '\\') c = '/';
  }
  std::string norm_ws(ws_utf8);
  for (char& c : norm_ws) {
    if (c == '\\') c = '/';
  }
  while (norm_ws.size() > 1 && norm_ws.back() == '/') norm_ws.pop_back();
  if (!norm_ws.empty() && norm_p.size() > norm_ws.size() + 1) {
    bool match = true;
    for (size_t i = 0; i < norm_ws.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(norm_p[i])) !=
          std::tolower(static_cast<unsigned char>(norm_ws[i]))) {
        match = false;
        break;
      }
    }
    if (match && norm_p[norm_ws.size()] == '/') {
      return norm_p.substr(norm_ws.size() + 1);
    }
  }
  return norm_p;
}

std::wstring formatSubagentSettledTitle(std::string_view reason, bool en, const TrFn& tr) {
  if (reason == "completed") return trText(tr, en, L"子智能体已完成任务", L"Subagent run completed");
  if (reason == "aborted") return trText(tr, en, L"子智能体任务已停止", L"Subagent run stopped");
  if (reason == "error") return trText(tr, en, L"子智能体执行失败", L"Subagent run failed");
  if (reason == "max-tokens") return trText(tr, en, L"子智能体已达 token 上限", L"Subagent reached the token limit");
  if (reason == "refusal") return trText(tr, en, L"子智能体拒绝执行", L"Subagent declined the task");
  if (reason.empty()) return trText(tr, en, L"子任务状态更新", L"Subtask status updated");
  return trText(tr, en, L"子智能体异常结束", L"Subagent run ended unexpectedly");
}

std::wstring formatTurnTriggerTitle(std::string_view k, bool en, const TrFn& tr) {
  if (k == "goal") return trText(tr, en, L"目标推进", L"Goal check");
  if (k == "agent-message") return trText(tr, en, L"收到任务消息", L"Task message received");
  if (k == "team-message") return trText(tr, en, L"收到团队消息", L"Team message received");
  if (k == "subagent-settled" || k == "subagent-notification") {
    return trText(tr, en, L"子任务状态更新", L"Subtask status updated");
  }
  if (k == "tool-jobs") return trText(tr, en, L"后台任务状态更新", L"Background task updated");
  if (k == "cordis-host-runner") return trText(tr, en, L"插件状态更新", L"Plugin status updated");
  if (k == "schedule") return trText(tr, en, L"自动化任务", L"Automation task");
  if (k == "subagent") return trText(tr, en, L"子代理汇报", L"Subagent update");
  if (k == "team") return trText(tr, en, L"团队协作通知", L"Team message");
  if (k == "job") return trText(tr, en, L"后台任务状态更新", L"Background task updated");
  if (k == "github") return trText(tr, en, L"GitHub 事件", L"GitHub event");
  if (k == "webhook") return trText(tr, en, L"Webhook 触发", L"Webhook");
  if (k == "plugin") return trText(tr, en, L"插件状态更新", L"Plugin status updated");
  if (k == "request") return trText(tr, en, L"外部请求", L"External request");
  if (k == "session-auto-resume") return trText(tr, en, L"自动续跑", L"Auto resume");
  if (k == "im") return trText(tr, en, L"外部 IM 消息", L"IM message");
  if (k == "continue" || k == "continuation" || k == "retry") return trText(tr, en, L"继续生成", L"Continuation");
  return trText(tr, en, L"自动唤醒轮次", L"Triggered turn");
}

SessionViewProjector::SessionViewProjector() : SessionViewProjector(Options{}) {}

SessionViewProjector::SessionViewProjector(Options opts)
   : opts_(std::move(opts)),
      traj_proj_(opts_.workspace_utf8, opts_.english, opts_.tr),
      seen_initial_system_prompt_(opts_.skip_initial_system_prompt),
      max_human_turn_(opts_.forced_max_human_turn),
      recorded_preset_(opts_.initial_header_preset),
      preset_commitment_(opts_.initial_header_preset.empty() ? compat::SessionPresetCommitment::Unrecorded
                                                             : compat::SessionPresetCommitment::Recorded) {
  team_state_.team_id = opts_.session_id;
  if (opts_.preset_feedback_by_msg_id) {
    feedback_by_msg_id_ = *opts_.preset_feedback_by_msg_id;
  }
  if (opts_.preset_compaction_shadows) {
    for (const auto& [cid, seed] : *opts_.preset_compaction_shadows) {
      auto& dst = compactions_[cid];
      dst.shadowed_count = seed.shadowed_count;
      dst.shadowed_tokens = seed.shadowed_tokens;
      dst.manual = seed.manual;
      dst.emitted = false;
    }
  }
}

ProjectedSessionView SessionViewProjector::projectEvents(
    const std::vector<compat::SessionEvent>& events, Options opts) {
  SessionViewProjector proj(std::move(opts));
  for (const auto& ev : events) {
    proj.feed(ev);
  }
  return proj.finish();
}

void SessionViewProjector::ensureToolCallItem(uint64_t seq,
                                              int turn_num,
                                              int step_num,
                                              const std::string& call_id,
                                              const std::string& tool_name,
                                              const std::string& raw_args) {
  turns_[turn_num].has_process_evidence = true;
  turns_[turn_num].last_seq = std::max(turns_[turn_num].last_seq, seq);

  // 仅 PTC 编排调用需在 finish() 重挂原始参数，常规工具不再常驻 call_raw_args_
  if (!call_id.empty() && !raw_args.empty() && (tool_name == "run_code" || tool_name == "cua_run_code")) {
    call_raw_args_[call_id] = raw_args;
  }

  if (!call_id.empty()) {
    if (auto it = call_to_item_idx_.find(call_id); it != call_to_item_idx_.end() && it->second < raw_items_.size()) {
      auto& existing = raw_items_[it->second];
      if (existing.tool_args_utf8.empty() && !raw_args.empty()) {
        const auto* diffs = call_diffs_.contains(call_id) ? &call_diffs_[call_id] : nullptr;
        const auto* meta = call_metas_.contains(call_id) ? &call_metas_[call_id] : nullptr;
        ToolCardProjector::populateToolItem(tool_name, raw_args, call_id, opts_.workspace_utf8,
                                            opts_.english, opts_.tools, diffs, meta, existing,
                                            session_todos_, turns_[turn_num].deliverables,
                                            turns_[turn_num].changed_files, opts_.tr);
        if (tool_name == "run_code" || tool_name == "cua_run_code") {
          ptc_agg_.attachToRunCodeItem(call_id, raw_args, opts_.english, existing, opts_.tr);
        }
      }
      return;
    }
  }

  ChatDisplayItem item;
  item.stable_id = (seq << 16) | (event_local_id_++);
  item.seq = seq;
  item.turn = turn_num;
  item.step = step_num;
  item.kind = ChatDisplayItem::Kind::ToolCall;
  item.tool_done = false;
  item.collapsed = true;

  const auto* diffs = (!call_id.empty() && call_diffs_.contains(call_id)) ? &call_diffs_[call_id] : nullptr;
  const auto* meta = (!call_id.empty() && call_metas_.contains(call_id)) ? &call_metas_[call_id] : nullptr;
  ToolCardProjector::populateToolItem(tool_name, raw_args, call_id, opts_.workspace_utf8,
                                      opts_.english, opts_.tools, diffs, meta, item,
                                      session_todos_, turns_[turn_num].deliverables,
                                      turns_[turn_num].changed_files, opts_.tr);
  if (tool_name == "run_code" || tool_name == "cua_run_code") {
    ptc_agg_.attachToRunCodeItem(call_id, raw_args, opts_.english, item, opts_.tr);
  }
  if (!call_id.empty() && subagent_idx_by_call_.contains(call_id)) {
    const size_t sidx = subagent_idx_by_call_[call_id];
    if (sidx < spawned_subagents_.size()) {
      item.subagent_session_id = spawned_subagents_[sidx].child_session_id;
    }
  }
  if (item.tool_has_plan_review || item.tool_variant == ToolVariant::Question) {
    item.collapsed = false;
  }

  const size_t idx = raw_items_.size();
  if (!call_id.empty()) call_to_item_idx_[call_id] = idx;
  raw_items_.push_back(std::move(item));
}

void SessionViewProjector::flushPendingAttemptAsInterrupted(int turn_num, uint64_t seq) {
  (void)seq;
  if (!pending_attempt_.active || pending_attempt_.turn != turn_num) return;
  const bool en = opts_.english;
  if (!pending_attempt_.reasoning_utf8.empty()) {
    turns_[turn_num].has_process_evidence = true;
    ChatDisplayItem r;
    r.stable_id = (pending_attempt_.seq << 16) | 1ULL;
    r.seq = pending_attempt_.seq;
    r.turn = turn_num;
    r.step = pending_attempt_.step;
    r.kind = ChatDisplayItem::Kind::Reasoning;
    r.title = trText(opts_.tr, en, L"思考", L"Think");
    // 中断思考同样提取首个非空行并剥离粗体标记
    std::string r_preview;
    {
      size_t pos = 0;
      const auto& src = pending_attempt_.reasoning_utf8;
      while (pos < src.size()) {
        size_t eol = src.find('\n', pos);
        if (eol == std::string::npos) eol = src.size();
        std::string_view sv(src.data() + pos, eol - pos);
        while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) sv.remove_prefix(1);
        while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) sv.remove_suffix(1);
        if (!sv.empty()) {
          r_preview.assign(sv.data(), sv.size());
          break;
        }
        pos = (eol < src.size()) ? (eol + 1) : src.size();
      }
      for (size_t bp = r_preview.find("**"); bp != std::string::npos; bp = r_preview.find("**", bp)) {
        r_preview.erase(bp, 2);
      }
    }
    r.tool_summary = utf::utf8ToWide(utf::truncateUtf8Safe(r_preview, 140, "…"));
    r.body = utf::utf8ToWide(pending_attempt_.reasoning_utf8);
    r.interrupted = true;
    r.collapsed = true;
    raw_items_.push_back(std::move(r));
  }
  if (!pending_attempt_.text_utf8.empty()) {
    ChatDisplayItem a;
    a.stable_id = (pending_attempt_.seq << 16) | 2ULL;
    a.seq = pending_attempt_.seq;
    a.turn = turn_num;
    a.step = pending_attempt_.step;
    a.kind = ChatDisplayItem::Kind::Assistant;
    a.title = L"DeepSeek";
    a.body = utf::utf8ToWide(pending_attempt_.text_utf8);
    a.interrupted = true;
    a.collapsed = false;
    raw_items_.push_back(std::move(a));
    if (turns_[turn_num].response_preview.empty()) {
      turns_[turn_num].response_preview = collapsePreviewUtf8(pending_attempt_.text_utf8, 120);
    }
  }
  pending_attempt_ = PendingAttemptState{};
}

void SessionViewProjector::emitTurnTailIfNeeded(int turn_num, uint64_t end_seq, bool allow_mid_insert) {
  auto it = turns_.find(turn_num);
  if (it == turns_.end() || it->second.tail_emitted) return;
  auto& ta = it->second;
  if (!ta.has_process_evidence && ta.response_preview.empty() &&
      ta.changed_files.empty() && ta.deliverables.empty()) {
    return;
  }
  ta.tail_emitted = true;
  if (end_seq > 0) ta.last_seq = std::max(ta.last_seq, end_seq);
  if (ta.end_ms > ta.start_ms && ta.start_ms > 0) {
    ta.usage.duration_ms = ta.end_ms - ta.start_ms;
  }

  ChatDisplayItem tail;
  tail.stable_id = (static_cast<uint64_t>(turn_num) << 32) | 0xE000ULL;
  tail.seq = ta.last_seq;
  tail.end_seq = ta.turn_end_seq.value_or(0);
  tail.turn = turn_num;
  tail.kind = ChatDisplayItem::Kind::TurnTail;
  tail.collapsed = false;
  tail.turn_tokens = ta.usage.total_tokens;
  tail.usage_breakdown = ta.usage;
  tail.deliverables = ta.deliverables;
  tail.created_schedules = ta.created_schedules;
  tail.assistant_msg_id = ta.last_assistant_msg_id;
  tail.feedback = ta.feedback;
  tail.has_asst_reply = ta.has_asst_reply;
  // 已收到正式 turn/end（持久关闭）且存在最终助手正文即可分支；后续工具/重试/错误等 trailing work 不阻断，
  // interrupted 结束与缺失 turn/end 的崩溃中断轮仍禁用。
  tail.can_fork_turn = ta.turn_end_seq.has_value() && ta.has_asst_reply && !ta.end_interrupted;
  tail.ends_with_response = ta.has_asst_reply && !ta.has_post_prose_block && !ta.hit_max_tokens;
  tail.timestamp_label = formatTimestampLabel(ta.end_ms > 0 ? ta.end_ms : ta.start_ms, opts_.english, opts_.tr);
  tail.changed_files.reserve(ta.changed_files.size());
  for (auto& [_, cf] : ta.changed_files) {
    tail.changed_files.push_back(std::move(cf));
  }
  // 仅在 finish() 阶段允许中间插入（此时全部索引映射已消费完毕），feed() 期始终尾插以保证索引稳定
  if (allow_mid_insert) {
    size_t insert_pos = raw_items_.size();
    for (size_t idx = raw_items_.size(); idx > 0; --idx) {
      if (raw_items_[idx - 1].turn == turn_num) {
        insert_pos = idx;
        break;
      }
    }
    raw_items_.insert(raw_items_.begin() + static_cast<std::ptrdiff_t>(insert_pos), std::move(tail));
  } else {
    raw_items_.push_back(std::move(tail));
  }
}

int SessionViewProjector::resolveWindowCutoffTurn() const noexcept {
  if (opts_.max_materialized_turns <= 0) return 0;
  int remaining = opts_.max_materialized_turns;
  for (auto it = turns_.rbegin(); it != turns_.rend(); ++it) {
    if (it->first <= 0) continue;
    --remaining;
    if (remaining == 0) return it->first;
  }
  return 0;
}

void SessionViewProjector::pruneMaterializedBeforeTurn(int cutoff_turn) {
  if (opts_.max_materialized_turns <= 0 || cutoff_turn <= window_min_turn_ || cutoff_turn <= 1) return;

  // 保留紧贴窗口起点之前的轮间节点（例如上一轮结束后落盘的压缩检查点），仅淘汰更早历史轮的展示项
  uint64_t prev_turn_last_seq = 0;
  for (const auto& [t_num, ta] : turns_) {
    if (t_num > 0 && t_num < cutoff_turn) {
      prev_turn_last_seq = std::max(prev_turn_last_seq, ta.last_seq);
    }
  }

  const size_t old_size = raw_items_.size();
  std::vector<size_t> remap(old_size, SIZE_MAX);
  std::vector<ChatDisplayItem> kept;
  kept.reserve(std::min<size_t>(old_size, 512));

  for (size_t i = 0; i < old_size; ++i) {
    auto& item = raw_items_[i];
    const bool drop =
        (item.turn > 0 && item.turn < cutoff_turn) ||
        (item.turn == 0 && prev_turn_last_seq > 0 && item.seq <= prev_turn_last_seq);
    if (drop) {
      if (!item.call_id.empty()) {
        call_raw_args_.erase(item.call_id);
        call_diffs_.erase(item.call_id);
        call_metas_.erase(item.call_id);
        ptc_agg_.eraseParent(item.call_id);
      }
      continue;
    }
    remap[i] = kept.size();
    kept.push_back(std::move(item));
  }
  raw_items_ = std::move(kept);

  auto remapIndexMap = [&](auto& map) {
    for (auto it = map.begin(); it != map.end();) {
      const size_t ni = (it->second < remap.size()) ? remap[it->second] : SIZE_MAX;
      if (ni == SIZE_MAX) {
        it = map.erase(it);
      } else {
        it->second = ni;
        ++it;
      }
    }
  };
  remapIndexMap(call_to_item_idx_);
  remapIndexMap(cmd_to_item_idx_);
  remapIndexMap(retry_to_item_idx_);
  remapIndexMap(retry_step_to_idx_);

  if (last_human_item_idx_ < remap.size()) {
    last_human_item_idx_ = remap[last_human_item_idx_];
  } else {
    last_human_item_idx_ = SIZE_MAX;
  }
  for (auto& idx : skill_batch_human_indices_) {
    idx = idx < remap.size() ? remap[idx] : SIZE_MAX;
  }
  skill_batch_human_indices_.erase(
      std::remove(skill_batch_human_indices_.begin(), skill_batch_human_indices_.end(), SIZE_MAX),
      skill_batch_human_indices_.end());
  if (pending_attempt_.active && pending_attempt_.turn < cutoff_turn) {
    pending_attempt_.active = false;
  }

  // 仅释放在窗口之外的历史轮重型变更/交付物载荷，保留统计与 TurnNavItem 摘要
  for (auto& [t_num, ta] : turns_) {
    if (t_num > 0 && t_num < cutoff_turn) {
      ta.changed_files.clear();
      ta.deliverables.clear();
      ta.created_schedules.clear();
      ta.tail_emitted = true;
    }
  }
  window_min_turn_ = cutoff_turn;
}

void SessionViewProjector::applySurfaceLedger(std::string_view ev_type,
                                              uint64_t ev_seq,
                                              int64_t ev_bytes,
                                              const compat::SurfaceOp& surface_op,
                                              const std::string& compaction_id,
                                              const std::string& source_cmd_id) {
  size_t insert_pos = surface_spans_.size();
  if (std::holds_alternative<compat::SurfaceReplace>(surface_op)) {
    const auto rep = std::get<compat::SurfaceReplace>(surface_op);
    size_t first = surface_spans_.size();
    size_t last = surface_spans_.size();
    for (size_t i = 0; i < surface_spans_.size(); ++i) {
      if (surface_spans_[i].shadowed) continue;
      if (first == surface_spans_.size() && surface_spans_[i].seq == rep.start_seq) first = i;
      if (surface_spans_[i].seq == rep.end_seq) last = i;
    }
    int shadowed_cnt = 0;
    int64_t shadowed_bytes = 0;
    if (first < surface_spans_.size() && last < surface_spans_.size()) {
      if (first > last) std::swap(first, last);
      if (first == 0 && surface_spans_[0].is_system) first = 1;
      insert_pos = first;
      for (size_t i = first; i <= last && i < surface_spans_.size(); ++i) {
        auto& sp = surface_spans_[i];
        if (!sp.shadowed && !sp.is_system) {
          sp.shadowed = true;
          ++shadowed_cnt;
          shadowed_bytes += sp.bytes;
        }
      }
    }
    auto& crec = compactions_[compaction_id.empty() ? std::to_string(ev_seq) : compaction_id];
    if (crec.shadowed_count == 0) crec.shadowed_count = shadowed_cnt;
    if (crec.shadowed_tokens == 0) crec.shadowed_tokens = (shadowed_bytes + 3) / 4;
    if (!source_cmd_id.empty()) crec.manual = true;
  }
  const SurfaceSpan new_span{ev_seq, ev_bytes, ev_type == "system/message", false};
  if (insert_pos < surface_spans_.size()) {
    surface_spans_.insert(surface_spans_.begin() + static_cast<std::ptrdiff_t>(insert_pos), new_span);
  } else {
    surface_spans_.push_back(new_span);
  }
}

}  // namespace dsh::ui
