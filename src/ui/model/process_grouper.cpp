#include "ui/model/process_grouper.h"

#include "ui/model/tool_card_projector.h"

#include <algorithm>
#include <cwchar>

namespace dsh::ui {

// 运行时长向下取整到秒（最少 1 秒），中文无多余空格
std::wstring formatRunDuration(int64_t ms, bool english, const TrFn& tr) {
  const int64_t total_sec = std::max<int64_t>(1, std::max<int64_t>(1000, ms) / 1000);
  const int64_t hours = total_sec / 3600;
  const int64_t mins = (total_sec % 3600) / 60;
  const int64_t secs = total_sec % 60;
  const std::wstring hours_s = std::to_wstring(hours);
  const std::wstring mins_s = std::to_wstring(mins);
  const std::wstring secs_s = std::to_wstring(secs);
  // 时长单位与模板对齐内置词典（subagent.duration.*），非中英语种不再回退英文。
  if (hours > 0) {
    std::wstring out = trText(tr, english, L"{hours}小时{minutes}分{seconds}秒",
                              L"{hours}h {minutes}m {seconds}s");
    out = replaceWideToken(std::move(out), L"{hours}", hours_s);
    out = replaceWideToken(std::move(out), L"{minutes}", mins_s);
    return replaceWideToken(std::move(out), L"{seconds}", secs_s);
  }
  if (mins > 0) {
    std::wstring out = trText(tr, english, L"{minutes}分{seconds}秒", L"{minutes}m {seconds}s");
    out = replaceWideToken(std::move(out), L"{minutes}", mins_s);
    return replaceWideToken(std::move(out), L"{seconds}", secs_s);
  }
  return replaceWideToken(trText(tr, english, L"{seconds}秒", L"{seconds}s"), L"{seconds}", secs_s);
}

namespace {

// 识别方案审批顶层卡片（exit_plan_mode 及携带 planReview 载荷的 PTC 调用），绝不折入 ProcessGroup
bool isPlanReviewToolItem(const ChatDisplayItem& item) {
  return item.isPlanReviewCard();
}

// ContextInjection / SystemPrompt / Reasoning / 普通 ToolCall / 自动 Compaction / Command 均归入二次过程组
bool isSecondaryGroupLeaf(const ChatDisplayItem& item) {
  switch (item.kind) {
    case ChatDisplayItem::Kind::ContextInjection:
    case ChatDisplayItem::Kind::SystemPrompt:
    case ChatDisplayItem::Kind::Reasoning:
    case ChatDisplayItem::Kind::Command:
      return true;
    case ChatDisplayItem::Kind::ToolCall:
      return !isPlanReviewToolItem(item);
    case ChatDisplayItem::Kind::Compaction:
      return !item.manual_compaction;
    default:
      return false;
  }
}

bool isTurnProcessContent(const ChatDisplayItem& item) {
  return isSecondaryGroupLeaf(item) || item.kind == ChatDisplayItem::Kind::ModelRetry;
}

bool isTurnBodyItem(const ChatDisplayItem& item) {
  return isTurnProcessContent(item) ||
         isPlanReviewToolItem(item) ||
         item.kind == ChatDisplayItem::Kind::Assistant ||
         item.kind == ChatDisplayItem::Kind::TurnError ||
         item.kind == ChatDisplayItem::Kind::TurnMaxTokens;
}

// 折叠多行空白并按 UTF-16 安全边界截断至 cap 字符（含省略号），避免切断代理对或保留尾随空格
std::wstring collapseInlineDetail(std::wstring_view raw, size_t cap = 160) {
  if (cap < 2) return {};
  std::wstring out;
  out.reserve(std::min<size_t>(raw.size(), cap + 2));
  bool prev_space = true;
  bool truncated = false;
  size_t i = 0;
  while (i < raw.size()) {
    const wchar_t ch = raw[i];
    const bool is_ws = (ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n');
    if (is_ws) {
      if (!prev_space) {
        if (out.size() + 1 >= cap) { truncated = true; break; }
        out.push_back(L' ');
      }
      prev_space = true;
      ++i;
      continue;
    }
    prev_space = false;
    const bool is_high_surr = (ch >= 0xD800 && ch <= 0xDBFF && (i + 1) < raw.size());
    const size_t step = is_high_surr ? 2u : 1u;
    if (out.size() + step >= cap) {
      truncated = true;
      break;
    }
    out.append(raw.substr(i, step));
    i += step;
  }
  while (!out.empty() && out.back() == L' ') out.pop_back();
  if (truncated && !out.empty()) out.push_back(L'…');
  return out;
}

}  // namespace

ChatPresentationPolicy ChatPresentationPolicy::forMode(std::string_view mode) noexcept {
  if (mode == "compact") {
    return {true, StepGroupingMode::Collapsed, false, false, false};
  }
  if (mode == "standard") {
    return {true, StepGroupingMode::Collapsed, true, true, false};
  }
  if (mode == "verbose") {
    return {false, StepGroupingMode::None, false, true, true};
  }
  // detailed（及 legacy normal / expanded）
  return {true, StepGroupingMode::History, true, true, false};
}

std::vector<ChatDisplayItem> ProcessGrouper::buildGroupedChatStream(
    std::vector<ChatDisplayItem>&& raw_items,
    const std::map<int, TurnProcessFacts>& turn_facts,
    int max_human_turn,
    const ProcessGroupingOptions& opts) {
  const ChatPresentationPolicy policy = ChatPresentationPolicy::forMode(opts.step_display_mode);
  const bool final_reply_only = (opts.folded_replies == "final_only") && policy.fold_completed_turns;
  const bool collapse_on_next_input = (opts.step_collapse_timing == "next_input");
  const bool en = opts.english;
  const TrFn& tr = opts.tr;

  // 预处理：将早于轮首 User/TurnTrigger 到达的预备上下文节点重排至轮首锚点之后
  {
    std::map<int, size_t> opener_idx;
    for (size_t i = 0; i < raw_items.size(); ++i) {
      const auto& it = raw_items[i];
      if (it.turn <= 0) continue;
      if ((it.kind == ChatDisplayItem::Kind::User || it.kind == ChatDisplayItem::Kind::TurnTrigger) &&
          !opener_idx.contains(it.turn)) {
        opener_idx[it.turn] = i;
      }
    }
    if (!opener_idx.empty()) {
      std::map<int, std::vector<ChatDisplayItem>> deferred_pre;
      std::vector<ChatDisplayItem> reordered;
      reordered.reserve(raw_items.size());
      for (size_t i = 0; i < raw_items.size(); ++i) {
        const int t = raw_items[i].turn;
        const auto oit = opener_idx.find(t);
        if (oit != opener_idx.end()) {
          if (i < oit->second && isTurnProcessContent(raw_items[i])) {
            deferred_pre[t].push_back(std::move(raw_items[i]));
            continue;
          }
          if (i == oit->second) {
            reordered.push_back(std::move(raw_items[i]));
            if (auto dit = deferred_pre.find(t); dit != deferred_pre.end()) {
              for (auto& pre_it : dit->second) reordered.push_back(std::move(pre_it));
              deferred_pre.erase(dit);
            }
            continue;
          }
        }
        reordered.push_back(std::move(raw_items[i]));
      }
      raw_items = std::move(reordered);
    }
  }

  // 第一遍：统计每轮步号（最后一步必须有 Assistant 且无 ToolCall 才算最终回答）
  struct TurnScan {
    bool has_body = false;
    int process_count = 0;
    int max_answer_step = 0;
    std::map<int, bool> step_has_tool;
    std::map<int, bool> step_has_assistant;
    int intermediate_reply_count = 0;
  };
  std::map<int, TurnScan> scans;
  for (const auto& it : raw_items) {
    if (it.turn <= 0) continue;
    auto& sc = scans[it.turn];
    if (isTurnBodyItem(it)) sc.has_body = true;
    if (isTurnProcessContent(it)) ++sc.process_count;
    if (it.kind == ChatDisplayItem::Kind::Assistant) {
      const int st = std::max(1, it.step);
      sc.max_answer_step = std::max(sc.max_answer_step, st);
      sc.step_has_assistant[st] = true;
    } else if (it.kind == ChatDisplayItem::Kind::ToolCall) {
      const int st = std::max(1, it.step);
      sc.max_answer_step = std::max(sc.max_answer_step, st);
      sc.step_has_tool[st] = true;
    } else if (it.kind == ChatDisplayItem::Kind::Reasoning) {
      sc.max_answer_step = std::max(sc.max_answer_step, std::max(1, it.step));
    }
  }

  std::vector<uint8_t> is_intermediate(raw_items.size(), 0);
  for (size_t i = 0; i < raw_items.size(); ++i) {
    const auto& it = raw_items[i];
    if (it.kind != ChatDisplayItem::Kind::Assistant || it.turn <= 0) continue;
    auto& sc = scans[it.turn];
    const int st = std::max(1, it.step);
    const bool has_final =
        (sc.max_answer_step > 0) &&
        sc.step_has_assistant[sc.max_answer_step] &&
        !sc.step_has_tool[sc.max_answer_step];
    if (!has_final || st < sc.max_answer_step) {
      is_intermediate[i] = 1;
      ++sc.intermediate_reply_count;
    }
  }

  // 计算每轮外层 TurnProcess 策略（所有已闭合且有内容的轮次均发射 TurnProcess，按内容与策略决定可折叠性）
  struct TurnControlState {
    bool enabled = false;
    bool foldable = false;
    bool collapsed = false;
    uint64_t turn_process_id = 0;
    bool header_emitted = false;
  };
  std::map<int, TurnControlState> turn_controls;
  for (const auto& [t_num, sc] : scans) {
    if (!sc.has_body) continue;
    const auto fit = turn_facts.find(t_num);
    const TurnProcessFacts facts = (fit != turn_facts.end()) ? fit->second : TurnProcessFacts{t_num};
    if (!facts.closed) continue;

    TurnControlState tc;
    tc.enabled = true;
    tc.turn_process_id = (static_cast<uint64_t>(t_num) << 32) | 0x9000ULL;

    const bool has_foldable_content =
        (sc.process_count > 0) || (final_reply_only && sc.intermediate_reply_count > 0);
    const bool always_open =
        !policy.fold_completed_turns || !has_foldable_content ||
        facts.failed || facts.aborted || facts.has_steering;
    tc.foldable = !always_open;
    if (always_open) {
      tc.collapsed = false;
    } else if (collapse_on_next_input) {
      tc.collapsed = (t_num < max_human_turn);
    } else {
      tc.collapsed = true;
    }
    turn_controls[t_num] = tc;
  }

  std::vector<ChatDisplayItem> out;
  out.reserve(raw_items.size() + turn_controls.size() * 2);

  size_t open_grp_idx = SIZE_MAX;
  uint64_t open_grp_id = 0;
  int open_grp_turn = 0;
  std::map<int, uint32_t> next_grp_seq_by_turn;
  ProcessActivityCounts grp_counts{};
  bool grp_has_running_tool = false;
  uint64_t grp_live_seq = 0;
  ProcessActivityCategory grp_live_cat = ProcessActivityCategory::Thinking;
  std::wstring grp_live_detail;

  auto finalizeSecondaryGroup = [&](bool is_turn_tail_live) {
    if (open_grp_idx == SIZE_MAX || open_grp_idx >= out.size()) return;
    auto& grp = out[open_grp_idx];
    const auto fit = turn_facts.find(open_grp_turn);
    const bool turn_closed = (fit != turn_facts.end()) ? fit->second.closed : true;
    const bool defer_latest = collapse_on_next_input && (open_grp_turn >= max_human_turn);

    // 分组判定：
    // grouped = (stepGrouping == Collapsed) || (stepGrouping == History && turnClosed && !deferLatest)
    const bool grouped =
        (policy.step_grouping == StepGroupingMode::Collapsed) ||
        (policy.step_grouping == StepGroupingMode::History && turn_closed && !defer_latest);

    const bool live_open_group = (!turn_closed && is_turn_tail_live);
    grp.group_header_hidden = !grouped;
    grp.group_live = live_open_group;
    grp.bounded_scroll_when_expanded = grouped;
    grp.collapsed = grouped;

    const uint8_t closed_icon = static_cast<uint8_t>(grp_counts.primaryCategory());
    std::wstring closed_title = grp_counts.formatSummary(en, tr);
    if (live_open_group) {
      const ProcessActivityCategory active_cat =
          grp_has_running_tool ? grp_live_cat : ProcessActivityCategory::Thinking;
      grp.group_icon_cat = static_cast<uint8_t>(active_cat);
      grp.group_closed_icon_cat = closed_icon;
      grp.group_closed_title = std::move(closed_title);
      // 组内已有非上下文工作且暂无运行中工具时显示「{摘要}，正在思考下一步」
      if (grp_has_running_tool) {
        grp.title = ProcessActivityCounts::formatLiveVerb(active_cat, en, tr);
      } else {
        grp.title = grp_counts.formatThinkingNext(en, tr);
      }
      // 仅由运行中工具填充实时副标题；思考态留空由视图层实时读取 streamingReasoning（避免历史 Step 1 静态思考冻结）
      if (policy.live_process_detail && grp_has_running_tool) {
        grp.group_live_detail = collapseInlineDetail(grp_live_detail, 160);
      } else {
        grp.group_live_detail.clear();
      }
    } else {
      grp.group_icon_cat = closed_icon;
      grp.group_closed_icon_cat = closed_icon;
      grp.title = std::move(closed_title);
      grp.group_closed_title.clear();
      grp.group_live_detail.clear();
    }

    open_grp_idx = SIZE_MAX;
    open_grp_id = 0;
    grp_counts = ProcessActivityCounts{};
    grp_has_running_tool = false;
    grp_live_seq = 0;
    grp_live_cat = ProcessActivityCategory::Thinking;
    grp_live_detail.clear();
  };

  auto ensureTurnProcessHeader = [&](int turn_num) -> uint64_t {
    auto tcit = turn_controls.find(turn_num);
    if (tcit == turn_controls.end() || !tcit->second.enabled) return 0;
    auto& tc = tcit->second;
    if (!tc.header_emitted) {
      tc.header_emitted = true;
      const auto fit = turn_facts.find(turn_num);
      const TurnProcessFacts facts = (fit != turn_facts.end()) ? fit->second : TurnProcessFacts{turn_num};
      const bool has_duration = (facts.start_ms > 0 && facts.end_ms >= facts.start_ms);
      const int64_t dur_ms = has_duration ? std::max<int64_t>(1000, facts.end_ms - facts.start_ms) : 0;

      ChatDisplayItem tp;
      tp.stable_id = tc.turn_process_id;
      tp.turn = turn_num;
      tp.kind = ChatDisplayItem::Kind::TurnProcess;
      tp.duration_ms = dur_ms;
      tp.collapsed = tc.collapsed;
      tp.turn_foldable = tc.foldable;
      tp.interrupted = facts.aborted;
      tp.is_error = facts.failed;

      if (facts.aborted) {
        tp.title = trText(tr, en, L"已停止", L"Stopped");
      } else if (facts.failed) {
        tp.title = trText(tr, en, L"处理失败", L"Failed");
      } else if (has_duration) {
        tp.title = trText(tr, en, L"已完成，用时 ", L"Completed in ") +
                   formatRunDuration(dur_ms, en, tr);
      } else {
        tp.title = trText(tr, en, L"已完成", L"Completed");
      }
      out.push_back(std::move(tp));
    }
    return tc.turn_process_id;
  };

  auto ensureSecondaryGroup = [&](int turn_num, uint64_t outer_tp_id) -> uint64_t {
    if (open_grp_idx != SIZE_MAX && open_grp_turn == turn_num) {
      return open_grp_id;
    }
    finalizeSecondaryGroup(false);
    const uint32_t gseq = ++next_grp_seq_by_turn[turn_num];

    ChatDisplayItem grp;
    grp.stable_id = (static_cast<uint64_t>(turn_num) << 32) | (0xA000ULL + gseq);
    grp.parent_turn_process_id = outer_tp_id;
    grp.turn = turn_num;
    grp.kind = ChatDisplayItem::Kind::ProcessGroup;

    open_grp_id = grp.stable_id;
    open_grp_turn = turn_num;
    open_grp_idx = out.size();
    out.push_back(std::move(grp));
    return open_grp_id;
  };

  for (size_t i = 0; i < raw_items.size(); ++i) {
    ChatDisplayItem item = std::move(raw_items[i]);

    if (isSecondaryGroupLeaf(item) && item.turn > 0) {
      const uint64_t outer_tp = ensureTurnProcessHeader(item.turn);
      const uint64_t gid = ensureSecondaryGroup(item.turn, outer_tp);
      item.parent_turn_process_id = outer_tp;
      item.parent_group_id = gid;
      // 问答卡与方案审批卡保留默认展开态，其余工作步骤叶子默认折叠
      const bool preserve_expanded =
          (item.kind == ChatDisplayItem::Kind::ToolCall) &&
          (item.tool_variant == ToolVariant::Question || item.tool_has_plan_review);
      if (!preserve_expanded) item.collapsed = true;

      if (item.kind == ChatDisplayItem::Kind::Reasoning) {
        grp_counts.addThinking();
      } else if (item.kind == ChatDisplayItem::Kind::ContextInjection ||
                 item.kind == ChatDisplayItem::Kind::SystemPrompt) {
        grp_counts.addContext();
      } else if (item.kind == ChatDisplayItem::Kind::Command ||
                 item.kind == ChatDisplayItem::Kind::Compaction) {
        ++grp_counts.non_context_blocks;
      } else if (item.kind == ChatDisplayItem::Kind::ToolCall) {
        grp_counts.addToolCall(item);
        if (!item.tool_done && !item.interrupted) {
          if (item.seq >= grp_live_seq) {
            grp_has_running_tool = true;
            grp_live_seq = item.seq;
            grp_live_cat = ProcessActivityCounts::classifyTool(item.tool_name);
            grp_live_detail = !item.tool_file_path.empty()
                                  ? item.tool_file_path
                                  : (!item.tool_summary.empty() ? item.tool_summary : item.tool_name);
          }
          // PTC 运行中子调用优先于外层 run_code 作为实时活动详情（仅父调用仍运行时生效）
          for (const auto& sc : item.sub_calls) {
            if (sc.running) {
              grp_has_running_tool = true;
              grp_live_seq = std::max(grp_live_seq, item.seq);
              grp_live_cat = ProcessActivityCounts::classifyTool(sc.name);
              grp_live_detail = !sc.file_path.empty()
                                    ? sc.file_path
                                    : (!sc.summary.empty() ? sc.summary : sc.name);
            }
          }
        }
      }
      out.push_back(std::move(item));
      continue;
    }

    // ModelRetry：打断当前二级分组，仍归属外层 TurnProcess
    if (item.kind == ChatDisplayItem::Kind::ModelRetry && item.turn > 0) {
      const uint64_t outer_tp = ensureTurnProcessHeader(item.turn);
      finalizeSecondaryGroup(false);
      item.parent_turn_process_id = outer_tp;
      item.collapsed = true;
      out.push_back(std::move(item));
      continue;
    }

    // 中间进度回复（folded_replies == "final_only" 时归入外层 TurnProcess 折叠控制）
    if (item.kind == ChatDisplayItem::Kind::Assistant && is_intermediate[i] && item.turn > 0) {
      const uint64_t outer_tp = ensureTurnProcessHeader(item.turn);
      finalizeSecondaryGroup(false);
      if (final_reply_only && outer_tp != 0) {
        item.parent_turn_process_id = outer_tp;
      }
      out.push_back(std::move(item));
      continue;
    }

    // 所有被后续节点打断的二级分组均已结束（绝不标为 live），随后若是本轮正文/错误/方案卡片补齐 TurnProcess 头
    finalizeSecondaryGroup(false);
    if (isTurnBodyItem(item) && item.turn > 0) {
      (void)ensureTurnProcessHeader(item.turn);
    }
    if (isPlanReviewToolItem(item)) {
      item.parent_group_id = 0;
      item.parent_turn_process_id = 0;
      item.collapsed = false;
    }
    out.push_back(std::move(item));
  }

  // 仅流末尾尚未闭合轮次的尾部二级分组保持 live 状态
  const auto fit = turn_facts.find(open_grp_turn);
  const bool open_turn_live = (fit != turn_facts.end()) && !fit->second.closed;
  finalizeSecondaryGroup(open_turn_live);

  return out;
}

}  // namespace dsh::ui
