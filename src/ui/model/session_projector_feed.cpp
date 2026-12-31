#include "ui/model/session_projector.h"

#include "agent/exec_host_policy.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/session_store.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <sstream>

#include "ui/model/session_projector_internal.h"

namespace dsh::ui {

void SessionViewProjector::feed(const compat::SessionEvent& ev) {
  if (ev.type == "tool/result" && !ev.packed_tool_content.empty()) {
    // 入口统一按需解包一次，保证轨迹投影、Prompt Surface 字节账本与卡片渲染全部读取完整正文且无重复解压；
    // 解包失败时保留原压缩副本并终止本条处理，杜绝空正文或递归风险
    compat::SessionEvent unpacked = ev;
    if (!compat::SessionStore::restoreToolResultContentInPlace(unpacked)) return;
    feed(unpacked);
    return;
  }
  // 每条事件局部序号归 1，保证 (ev.seq << 16) | event_local_id_ 在任意局部区间投影下完全确定
  event_local_id_ = 1;
  if (ev.time_ms > 0) {
    min_time_ms_ = std::min(min_time_ms_, ev.time_ms);
    max_time_ms_ = std::max(max_time_ms_, ev.time_ms);
  }
  const bool en = opts_.english;
  const TrFn& tr = opts_.tr;

  // 共享任务板与团队模式状态回放（含 session/end-seed 分叉边界重置）
  if (ev.type == "session/end-seed" || ev.type == "team/mode" || ev.type == "team/task") {
    agent::applyTeamSessionEvent(team_state_, ev);
  }

  // 先推进结构化轮次/步骤定位，再送入轨迹投影器
  if (ev.type == "turn/start") {
    has_turn_start_ = true;
    skill_batch_human_indices_.clear();
    if (preset_commitment_ == compat::SessionPresetCommitment::Recorded) {
      preset_commitment_ = compat::SessionPresetCommitment::Started;
    }
    in_turn_ = true;
    continuation_.onTurnStart();
    cur_turn_ = (ev.data.is_object() && ev.data.contains("turn") && ev.data["turn"].is_number_integer())
                    ? ev.data["turn"].get<int>()
                    : (turn_count_ + 1);
    cur_step_ = 1;
    ++turn_count_;
    auto& ta = turns_[cur_turn_];
    ta.start_seq = ev.seq;
    ta.last_seq = ev.seq;
    ta.start_ms = ev.time_ms;
    auto& tf = turn_facts_[cur_turn_];
    tf.turn = cur_turn_;
    tf.start_ms = ev.time_ms;

    // 单遍流式窗口滞回批量淘汰：超出窗口一定步长后批量裁剪旧轮展示节点，降低搬运次数同时锁住扫描峰值内存
    if (opts_.max_materialized_turns > 0) {
      const int hysteresis = std::max(4, opts_.max_materialized_turns / 2);
      const int cutoff = resolveWindowCutoffTurn();
      if (cutoff > 1 && cutoff - window_min_turn_ >= hysteresis) {
        pruneMaterializedBeforeTurn(cutoff);
      }
    }

    if (ev.data.is_object() && ev.data.contains("trigger") && ev.data["trigger"].is_object()) {
      const auto& trig = ev.data["trigger"];
      const std::string tkind = safeJsonStr(trig, "kind");
      if (!tkind.empty() && tkind != "user") {
        // 标记已存在轮首唤醒锚点，避免后续合成 user/message 重复发射 TurnTrigger
        ta.has_turn_opener = true;
        ChatDisplayItem ti;
        ti.stable_id = (ev.seq << 16) | (event_local_id_++);
        ti.seq = ev.seq;
        ti.turn = cur_turn_;
        ti.kind = ChatDisplayItem::Kind::TurnTrigger;
        ti.collapsed = false;
        ti.tool_name = utf::utf8ToWide(tkind);
        ti.trigger_stop_reason = safeJsonStr(trig, "stopReason");
        ti.trigger_sender_session_id = safeJsonStr(trig, "senderSessionId");
        ti.title = (tkind == "subagent-settled")
                       ? formatSubagentSettledTitle(ti.trigger_stop_reason, en, tr)
                       : formatTurnTriggerTitle(tkind, en, tr);
        std::string detail = safeJsonStr(trig, "body");
        if (detail.empty()) detail = safeJsonStr(trig, "title");
        if (detail.empty()) detail = safeJsonStr(trig, "reason");
        if (!detail.empty()) {
          ti.body = utf::utf8ToWide(utf::capUtf8Prefix(detail, 16384));
        }
        ti.timestamp_label = formatTimestampLabel(ev.time_ms, en, tr);
        raw_items_.push_back(std::move(ti));
      }
    }
  } else if (ev.type == "step/start") {
    ++step_count_;
    continuation_.onStepOrAssistantMessage();
    if (ev.data.is_object() && ev.data.contains("turn") && ev.data["turn"].is_number_integer()) {
      cur_turn_ = ev.data["turn"].get<int>();
    }
    if (ev.data.is_object() && ev.data.contains("step") && ev.data["step"].is_number_integer()) {
      cur_step_ = ev.data["step"].get<int>();
    }
    open_step_ = {true, cur_turn_, cur_step_, ev.time_ms, -1, active_provider_, active_model_};
  }

  turns_[cur_turn_].last_seq = std::max(turns_[cur_turn_].last_seq, ev.seq);
  if (opts_.include_trajectory) {
    traj_proj_.feed(ev, cur_turn_, cur_step_);
  }

  // 维护轻量级 Prompt Surface 字节账本：优先直接复用原始行 "data" 字节跨度，杜绝全日志 dump() 重序列化
  if (compat::isSurfaceEventType(ev.type)) {
    std::string cid;
    std::string cmd_id;
    if (std::holds_alternative<compat::SurfaceReplace>(ev.surface_op) &&
        ev.data.is_object() && ev.data.contains("source") && ev.data["source"].is_object()) {
      cid = safeJsonStr(ev.data["source"], "compactionId");
      cmd_id = safeJsonStr(ev.data["source"], "sourceCommandId");
    }
    int64_t ev_bytes = static_cast<int64_t>(ev.raw_data_bytes);
    if (ev_bytes == 0 && !ev.data.is_null()) {
      try {
        ev_bytes = static_cast<int64_t>(ev.data.dump().size());
      } catch (...) {
      }
    }
    applySurfaceLedger(ev.type, ev.seq, ev_bytes, ev.surface_op, cid, cmd_id);
  }

  // 首条初始完整 system/message 隐藏，对话中段带 sections 归属的增量更新在对话流中可见
  if (ev.type == "system/message" && ev.data.is_object()) {
    const nlohmann::json& mj = (ev.data.contains("message") && ev.data["message"].is_object())
                                   ? ev.data["message"]
                                   : ev.data;
    const llm::Message sm = llm::messageFromJson(mj);
    const bool is_initial = !seen_initial_system_prompt_;
    seen_initial_system_prompt_ = true;
    const bool has_sections = sm.source.is_object() && sm.source.contains("sections") &&
                              sm.source["sections"].is_array() && !sm.source["sections"].empty();
    const bool is_replace_head = std::holds_alternative<compat::SurfaceReplace>(ev.surface_op);
    if (!is_initial && has_sections && !is_replace_head) {
      const int sp_turn = in_turn_ ? cur_turn_ : 0;
      if (sp_turn > 0) turns_[sp_turn].has_process_evidence = true;
      std::string full_text;
      for (const auto& blk : sm.content) {
        if (blk.type == llm::ContentBlock::Type::Text && !blk.text.empty()) {
          if (!full_text.empty()) full_text += "\n\n";
          full_text += blk.text;
        }
      }
      std::vector<std::wstring> sec_names;
      for (const auto& sec : sm.source["sections"]) {
        if (sec.is_object()) {
          const std::string sn = safeJsonStr(sec, "name");
          if (!sn.empty()) sec_names.push_back(utf::utf8ToWide(sn));
        }
      }
      ChatDisplayItem sp;
      sp.stable_id = (ev.seq << 16) | (event_local_id_++);
      sp.seq = ev.seq;
      sp.turn = sp_turn;
      sp.step = cur_step_;
      sp.kind = ChatDisplayItem::Kind::SystemPrompt;
      sp.title = trText(tr, en, L"系统提示词更新", L"System prompt update");
      if (sec_names.size() > 2) {
        sp.tool_summary = trTextSub(tr, en, L"{count} 个章节", L"{count} sections",
                                    L"{count}", std::to_wstring(sec_names.size()));
      } else {
        for (size_t i = 0; i < sec_names.size(); ++i) {
          if (i > 0) sp.tool_summary += L", ";
          sp.tool_summary += sec_names[i];
        }
      }
      // 保留 message content 文本数组供 SystemSectionsBody 按 contentIndex/noticeIndex 逐段呈现
      nlohmann::json ctx_src = sm.source;
      nlohmann::json ctexts = nlohmann::json::array();
      for (const auto& blk : sm.content) {
        ctexts.push_back(blk.type == llm::ContentBlock::Type::Text ? blk.text : std::string{});
      }
      ctx_src["_contentTexts"] = std::move(ctexts);
      sp.setContextSource(ctx_src);
      sp.context_form = "system-prompt";
      sp.body = utf::utf8ToWide(utf::capUtf8Prefix(full_text, 20000));
      sp.collapsed = true;
      raw_items_.push_back(std::move(sp));
    }
    return;
  }

  // 会话标题与继承标记：兜底标题优先级低于用户/模型显式标题，避免与并发标题插件产生展示分歧
  if (ev.type == "session/title" && ev.data.is_object() &&
      ev.data.contains("title") && ev.data["title"].is_string()) {
    std::string sk;
    if (ev.data.contains("source") && ev.data["source"].is_object()) {
      const auto& src = ev.data["source"];
      if (auto it = src.find("kind"); it != src.end() && it->is_string()) {
        sk = it->get<std::string>();
      }
    }
    if (sk == "fallback") {
      fallback_title_ = ev.data["title"].get<std::string>();
    } else {
      explicit_title_ = ev.data["title"].get<std::string>();
    }
    return;
  }
  if (ev.type == "agent-preset/selected" && ev.data.is_object()) {
    if (ev.data.contains("agentPreset") && ev.data["agentPreset"].is_string()) {
      const std::string p = ev.data["agentPreset"].get<std::string>();
      if (!p.empty()) {
        recorded_preset_ = p;
        if (preset_commitment_ != compat::SessionPresetCommitment::Started) {
          preset_commitment_ = compat::SessionPresetCommitment::Recorded;
        }
      }
    }
    return;
  }
  if (ev.type == "session/end-seed" && ev.data.is_object() && safeJsonBool(ev.data, "inherited", false)) {
    // fork 种子继承的 subagent/catalog 属于父会话，不是本会话自己的子代理目录。
    spawned_subagents_.clear();
    subagent_idx_by_id_.clear();
    subagent_idx_by_call_.clear();
    // 透传给 Timeline 等插件在 fork 边界清理继承的 prepared pending_import
    plugin_records_.emplace_back(ev.type, ev.data);
    // 消息撤回（origin="rewind"）保持单会话连续不显示分隔线；多次分叉仅在最后一条继承标记处显示唯一分隔线
    const bool matches_latest_seed =
        !opts_.latest_inherited_seed_seq.has_value() || ev.seq == *opts_.latest_inherited_seed_seq;
    if (!compat::isRewindOrigin(opts_.session_origin) && matches_latest_seed) {
      ChatDisplayItem div;
      div.stable_id = (ev.seq << 16) | (event_local_id_++);
      div.seq = ev.seq;
      div.kind = ChatDisplayItem::Kind::Divider;
      div.title = trText(tr, en, L"以上为继承的历史消息", L"Inherited history above");
      div.collapsed = false;
      raw_items_.push_back(std::move(div));
    }
    return;
  }

  // 模型选择、思考强度与上下文窗口上报
  if (ev.type == "model/selection" && ev.data.is_object()) {
    if (ev.data.contains("provider") && ev.data["provider"].is_string()) {
      active_provider_ = ev.data["provider"].get<std::string>();
    }
    if (ev.data.contains("model") && ev.data["model"].is_string()) {
      active_model_ = ev.data["model"].get<std::string>();
    }
    // 切换模型时若未携带 reasoningEffort 或值为 null/空串，同步清空思考强度避免旧模型档位残留
    if (ev.data.contains("reasoningEffort") && ev.data["reasoningEffort"].is_string()) {
      active_reasoning_effort_ = ev.data["reasoningEffort"].get<std::string>();
    } else {
      active_reasoning_effort_.clear();
    }
    return;
  }
  if (ev.type == "plan/mode" && ev.data.is_object()) {
    if (ev.data.contains("active") && ev.data["active"].is_boolean()) {
      plan_mode_ = ev.data["active"].get<bool>();
    } else if (ev.data.contains("enabled") && ev.data["enabled"].is_boolean()) {
      plan_mode_ = ev.data["enabled"].get<bool>();
    } else {
      plan_mode_ = false;
    }
    return;
  }
  if (ev.type == "request/context" && ev.data.is_object()) {
    if (ev.data.contains("contextWindow") && ev.data["contextWindow"].is_number_integer()) {
      const int64_t cw = ev.data["contextWindow"].get<int64_t>();
      if (cw > 0) reported_context_window_ = cw;
    }
    return;
  }
  if (ev.type == "request/header" && ev.data.is_object() &&
      ev.data.contains("header") && ev.data["header"].is_object()) {
    has_request_header_ = true;
    const auto& hdr = ev.data["header"];
    const bool has_cfg_obj = hdr.contains("config") && hdr["config"].is_object();
    const nlohmann::json& cfg = has_cfg_obj ? hdr["config"] : hdr;
    if (cfg.contains("provider") && cfg["provider"].is_string()) active_provider_ = cfg["provider"].get<std::string>();
    if (cfg.contains("model") && cfg["model"].is_string()) active_model_ = cfg["model"].get<std::string>();
    if (cfg.contains("reasoningEffort")) {
      if (cfg["reasoningEffort"].is_string()) {
        active_reasoning_effort_ = cfg["reasoningEffort"].get<std::string>();
      } else if (cfg["reasoningEffort"].is_null()) {
        active_reasoning_effort_.clear();
      }
    } else if (has_cfg_obj) {
      // 标准 request/header 的 config 在思考强度关闭时省略 reasoningEffort，缺省即清空
      active_reasoning_effort_.clear();
    }
    open_step_.provider = active_provider_;
    open_step_.model = active_model_;
    if (hdr.contains("tools") && hdr["tools"].is_array()) {
      if (ev.raw_data_bytes > 0) {
        tools_tokens_est_ = static_cast<int64_t>((ev.raw_data_bytes + 3u) / 4u);
        last_tools_json_ = nullptr;
      } else {
        last_tools_json_ = hdr["tools"];
      }
    }
    return;
  }
  if (ev.type == "request/header") {
    has_request_header_ = true;
    return;
  }

  // 活跃目标状态投影（兼容 goal/change 墓碑/phase 与 goal/update 载荷）
  if ((ev.type == "goal/update" || ev.type == "goal/change") && ev.data.is_object()) {
    if (safeJsonStr(ev.data, "operation") == "clear") {
      active_goal_.reset();
      return;
    }
    const nlohmann::json& payload =
        (ev.data.contains("goal") && ev.data["goal"].is_object()) ? ev.data["goal"] : ev.data;
    auto rec = agent::GoalRecord::fromJson(payload);
    if (ev.data.contains("roundsStarted") && ev.data["roundsStarted"].is_number_integer()) {
      rec.rounds_used = ev.data["roundsStarted"].get<int>();
    }
    if (ev.data.contains("createdAt") && ev.data["createdAt"].is_number_integer()) {
      rec.created_at_ms = ev.data["createdAt"].get<int64_t>();
    } else if (active_goal_.has_value() && active_goal_->id == rec.id && active_goal_->created_at_ms > 0) {
      rec.created_at_ms = active_goal_->created_at_ms;
    } else {
      rec.created_at_ms = ev.time_ms;
    }
    if (ev.data.contains("updatedAt") && ev.data["updatedAt"].is_number_integer()) {
      rec.updated_at_ms = ev.data["updatedAt"].get<int64_t>();
    } else {
      rec.updated_at_ms = ev.time_ms;
    }
    // 标准 goal/change 不携带 criteria；同 id 目标后续状态变更需保留既有验收清单
    if (active_goal_.has_value() && active_goal_->id == rec.id && !payload.contains("criteria")) {
      rec.criteria = std::move(active_goal_->criteria);
    }
    if (rec.status == "cancelled" || rec.status == "cleared" || rec.objective.empty()) active_goal_.reset();
    else active_goal_ = std::move(rec);
    return;
  }
  // DSH-N 伴随插件事件：叠加更新同 id 活跃目标的验收清单 criteria
  if (ev.type == agent::kGoalCriteriaEventType && ev.data.is_object()) {
    if (active_goal_.has_value() &&
        safeJsonStr(ev.data, "goalId") == active_goal_->id &&
        ev.data.contains("criteria") && ev.data["criteria"].is_array()) {
      auto trimWs = [](std::string_view sv) {
        while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
          sv.remove_prefix(1);
        }
        while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
          sv.remove_suffix(1);
        }
        return std::string(sv);
      };
      std::vector<agent::GoalCriterion> criteria;
      int idx = 1;
      for (const auto& item : ev.data["criteria"]) {
        if (item.is_object()) {
          agent::GoalCriterion c;
          c.id = safeJsonStr(item, "id", "c" + std::to_string(idx));
          std::string desc = safeJsonStr(item, "description");
          if (desc.empty()) desc = safeJsonStr(item, "text");
          c.description = trimWs(desc);
          c.met = safeJsonBool(item, "met", false);
          if (!c.description.empty()) criteria.push_back(std::move(c));
        } else if (item.is_string()) {
          std::string desc = trimWs(item.get_ref<const std::string&>());
          if (!desc.empty()) criteria.push_back({"c" + std::to_string(idx), std::move(desc), false});
        }
        ++idx;
      }
      active_goal_->criteria = std::move(criteria);
    }
    return;
  }
  // 压缩生命周期事件（compaction/start 实时进度条 + compaction/summary 与 compact-checkpoint 交互式压缩条）
  if (ev.type == "compaction/start" && ev.data.is_object()) {
    const std::string cid = safeJsonStr(ev.data, "compactionId", std::to_string(ev.seq));
    auto& crec = compactions_[cid];
    if (ev.data.contains("sourceCommandId") && !ev.data["sourceCommandId"].is_null()) {
      crec.manual = true;
    }
    if (!crec.emitted) {
      ChatDisplayItem ci;
      ci.stable_id = (ev.seq << 16) | (event_local_id_++);
      ci.seq = ev.seq;
      ci.turn = in_turn_ ? cur_turn_ : 0;
      ci.kind = ChatDisplayItem::Kind::Compaction;
      ci.manual_compaction = crec.manual;
      ci.call_id = cid;
      ci.tool_done = false;
      ci.collapsed = false;
      ci.title = trText(tr, en, L"正在压缩…", L"Compacting…");
      ci.timestamp_label = formatTimestampLabel(ev.time_ms, en, tr);
      raw_items_.push_back(std::move(ci));
    }
    return;
  }
  if (ev.type == "compaction/summary" && ev.data.is_object()) {
    const std::string cid = safeJsonStr(ev.data, "compactionId", std::to_string(ev.seq));
    auto& crec = compactions_[cid];
    if (ev.data.contains("shadowedSeqs") && ev.data["shadowedSeqs"].is_array()) {
      crec.shadowed_count = static_cast<int>(ev.data["shadowedSeqs"].size());
    }
    if (ev.data.contains("shadowedTokenCount") && ev.data["shadowedTokenCount"].is_number_integer()) {
      crec.shadowed_tokens = ev.data["shadowedTokenCount"].get<int64_t>();
    }
    if (ev.data.contains("sourceCommandId") && !ev.data["sourceCommandId"].is_null()) {
      crec.manual = true;
    }
    if (ev.data.contains("summary")) {
      if (ev.data["summary"].is_string()) {
        crec.summary_utf8 = ev.data["summary"].get<std::string>();
      } else if (ev.data["summary"].is_array()) {
        std::string joined;
        for (const auto& blk : ev.data["summary"]) {
          if (blk.is_object() && blk.contains("text") && blk["text"].is_string()) {
            if (!joined.empty()) joined.push_back('\n');
            joined.append(blk["text"].get_ref<const std::string&>());
          }
        }
        crec.summary_utf8 = std::move(joined);
      }
    }
    return;
  }
  if (ev.type == "compaction/end" && ev.data.is_object()) {
    const std::string cid = safeJsonStr(ev.data, "compactionId");
    // 标记未完结的 compaction/start 占位项待 finish() 清理，避免 feed() 期间 erase 破坏既有索引映射
    if (!cid.empty()) {
      for (auto& it : raw_items_) {
        if (it.kind == ChatDisplayItem::Kind::Compaction && !it.tool_done && it.call_id == cid) {
          it.call_id = "__drop_compaction__";
        }
      }
    }
    if (!cid.empty() && compactions_.contains(cid) && compactions_[cid].emitted) return;
    auto& crec = compactions_[cid.empty() ? std::to_string(ev.seq) : cid];
    if (!crec.emitted && ev.data.contains("error") && ev.data["error"].is_string()) {
      ChatDisplayItem ci;
      ci.stable_id = (ev.seq << 16) | (event_local_id_++);
      ci.seq = ev.seq;
      ci.turn = in_turn_ ? cur_turn_ : 0;
      ci.kind = ChatDisplayItem::Kind::Compaction;
      ci.tool_done = true;
      ci.is_error = true;
      ci.collapsed = false;
      ci.title = trText(tr, en, L"上下文压缩未完成", L"Context compaction failed");
      ci.body = utf::utf8ToWide(ev.data["error"].get<std::string>());
      raw_items_.push_back(std::move(ci));
      crec.emitted = true;
    }
    return;
  }

  // 斜杠命令生命周期（command/run + command/done；轮间执行的命令归属 turn=0 会话级，避免被吸入上一已闭合轮的 TurnProcess）
  if (ev.type == "command/run" && ev.data.is_object()) {
    const std::string cmd_id = safeJsonStr(ev.data, "commandId", std::to_string(ev.seq));
    const std::string name = safeJsonStr(ev.data, "name", "command");
    const std::string args = safeJsonStr(ev.data, "args");
    const int cmd_turn = in_turn_ ? cur_turn_ : 0;
    if (name == "team") {
      pending_team_cmds_[cmd_id] = PendingTeamCmd{ev.seq, cmd_turn, args};
      return;
    }
    // /compact 命令与压缩节点合并呈现，不额外渲染独立 Command 行
    if (name == "compact") {
      return;
    }
    ChatDisplayItem item;
    item.stable_id = (ev.seq << 16) | (event_local_id_++);
    item.seq = ev.seq;
    item.turn = cmd_turn;
    item.kind = ChatDisplayItem::Kind::Command;
    item.title = L"/" + utf::utf8ToWide(name);
    if (!args.empty()) item.tool_summary = utf::utf8ToWide(args);
    item.tool_done = false;
    item.collapsed = false;
    cmd_to_item_idx_[cmd_id] = raw_items_.size();
    raw_items_.push_back(std::move(item));
    return;
  }
  if (ev.type == "command/done" && ev.data.is_object()) {
    const std::string cmd_id = safeJsonStr(ev.data, "commandId");
    if (auto tit = pending_team_cmds_.find(cmd_id); tit != pending_team_cmds_.end()) {
      const bool is_err = (safeJsonStr(ev.data, "kind") == "error");
      if (is_err) {
        const std::string raw_txt = safeJsonStr(ev.data, "text");
        std::string first_line;
        std::istringstream iss(raw_txt);
        while (std::getline(iss, first_line)) {
          if (!first_line.empty() && first_line.back() == '\r') first_line.pop_back();
          if (!first_line.empty()) break;
        }
        ChatDisplayItem item;
        item.stable_id = (tit->second.seq << 16) | 1ULL;
        item.seq = tit->second.seq;
        item.turn = tit->second.turn;
        item.kind = ChatDisplayItem::Kind::Command;
        item.title = trText(tr, en, L"智能体团队协作", L"Agent teamwork");
        item.tool_summary = first_line.empty()
                                ? trText(tr, en, L"执行失败", L"Failed")
                                : trTextSub(tr, en, L"执行失败：{message}", L"Failed: {message}",
                                            L"{message}", utf::utf8ToWide(first_line));
        item.body = utf::utf8ToWide(raw_txt);
        item.tool_done = true;
        item.is_error = true;
        item.collapsed = true;
        raw_items_.push_back(std::move(item));
      }
      pending_team_cmds_.erase(tit);
      return;
    }
    auto it = cmd_to_item_idx_.find(cmd_id);
    if (it != cmd_to_item_idx_.end() && it->second < raw_items_.size()) {
      auto& target = raw_items_[it->second];
      target.tool_done = true;
      target.is_error = (safeJsonStr(ev.data, "kind") == "error");
      if (ev.data.contains("text") && ev.data["text"].is_string()) {
        target.body = utf::utf8ToWide(ev.data["text"].get<std::string>());
      }
    }
    return;
  }

  // 模型重试链（llm/retry + llm/retry-started）
  if (ev.type == "llm/retry" && ev.data.is_object()) {
    last_event_was_steering_ = false;
    turns_[cur_turn_].has_process_evidence = true;
    turns_[cur_turn_].has_post_prose_block = true;
    const std::string rid = safeJsonStr(ev.data, "retryId", std::to_string(ev.seq));
    const int attempt = static_cast<int>(safeJsonInt(ev.data, "retry", 1));
    const int max_r = static_cast<int>(safeJsonInt(ev.data, "maxRetries", 0));
    const int64_t delay_ms = safeJsonInt(ev.data, "delayMs", 0);
    const bool is_inf = (safeJsonStr(ev.data, "mode") == "always") || (max_r <= 0);
    std::string err_msg;
    std::string err_code;
    if (ev.data.contains("failure") && ev.data["failure"].is_object()) {
      err_code = safeJsonStr(ev.data["failure"], "code");
      err_msg = safeJsonStr(ev.data["failure"], "message");
    }
    const std::wstring formatted_err = formatFailureMessage(err_code, err_msg, en, tr, opts_.language);
    const uint64_t step_key = (static_cast<uint64_t>(std::max(0, cur_turn_)) << 32) |
                              static_cast<uint64_t>(std::max(0, cur_step_));
    auto it = retry_to_item_idx_.find(rid);
    if (it != retry_to_item_idx_.end() && it->second < raw_items_.size()) {
      auto& r = raw_items_[it->second];
      r.retry_attempt = attempt;
      r.retry_max = max_r;
      r.retry_delay_ms = delay_ms;
      r.retry_infinite = is_inf;
      r.retry_event_ms = ev.time_ms;
      r.retry_state = ChatDisplayItem::RetryState::Scheduled;
      r.error_code = utf::utf8ToWide(err_code);
      r.error_message = utf::utf8ToWide(err_msg);
      if (!formatted_err.empty()) r.body = formatted_err;
      retry_step_to_idx_[step_key] = it->second;
    } else {
      ChatDisplayItem r;
      r.stable_id = (ev.seq << 16) | (event_local_id_++);
      r.seq = ev.seq;
      r.turn = cur_turn_;
      r.step = cur_step_;
      r.kind = ChatDisplayItem::Kind::ModelRetry;
      r.retry_attempt = attempt;
      r.retry_max = max_r;
      r.retry_delay_ms = delay_ms;
      r.retry_infinite = is_inf;
      r.retry_event_ms = ev.time_ms;
      r.retry_state = ChatDisplayItem::RetryState::Scheduled;
      r.error_code = utf::utf8ToWide(err_code);
      r.error_message = utf::utf8ToWide(err_msg);
      r.body = formatted_err;
      r.collapsed = true;
      const size_t ridx = raw_items_.size();
      retry_to_item_idx_[rid] = ridx;
      retry_step_to_idx_[step_key] = ridx;
      raw_items_.push_back(std::move(r));
    }
    return;
  }
  if (ev.type == "llm/retry-started" && ev.data.is_object()) {
    const int t = static_cast<int>(safeJsonInt(ev.data, "turn", cur_turn_));
    const int s = static_cast<int>(safeJsonInt(ev.data, "step", cur_step_));
    if (last_step_usage_.valid && last_step_usage_.turn == t && last_step_usage_.step == s) {
      last_step_usage_.valid = false;
    }
    const uint64_t step_key = (static_cast<uint64_t>(std::max(0, t)) << 32) |
                              static_cast<uint64_t>(std::max(0, s));
    if (auto rit = retry_step_to_idx_.find(step_key);
        rit != retry_step_to_idx_.end() && rit->second < raw_items_.size()) {
      raw_items_[rit->second].retry_state = ChatDisplayItem::RetryState::Started;
    }
    return;
  }

  // 子代理派生与状态回写（subagent/catalog、subagent/descriptor，同时兼容旧格式 subagent/spawn、subagent/end）
  if ((ev.type == "subagent/catalog" || ev.type == "subagent/spawn" ||
       ev.type == "subagent/descriptor" || ev.type == "subagent/end") &&
      ev.data.is_object()) {
    std::string child_id = safeJsonStr(ev.data, "childId");
    if (child_id.empty()) child_id = safeJsonStr(ev.data, "childSessionId");
    if (child_id.empty()) child_id = safeJsonStr(ev.data, "sessionId");
    std::string call_id = safeJsonStr(ev.data, "callId");
    if (call_id.empty()) call_id = safeJsonStr(ev.data, "toolCallId");
    if (!child_id.empty()) {
      size_t idx = SIZE_MAX;
      if (auto it = subagent_idx_by_id_.find(child_id); it != subagent_idx_by_id_.end()) {
        idx = it->second;
      } else {
        idx = spawned_subagents_.size();
        subagent_idx_by_id_[child_id] = idx;
        SubagentSpawnRecord rec;
        rec.child_session_id = child_id;
        rec.turn = cur_turn_;
        rec.running = true;
        rec.parent_session_id = opts_.session_id;
        rec.started_at_ms = ev.time_ms > 0 ? ev.time_ms : nowEpochMs();
        spawned_subagents_.push_back(std::move(rec));
      }
      auto& rec = spawned_subagents_[idx];
      if (!call_id.empty()) {
        rec.call_id = call_id;
        subagent_idx_by_call_[call_id] = idx;
        if (auto cit = call_to_item_idx_.find(call_id); cit != call_to_item_idx_.end() && cit->second < raw_items_.size()) {
          raw_items_[cit->second].subagent_session_id = child_id;
        }
      }
      if (ev.data.contains("name") && ev.data["name"].is_string()) {
        rec.name = utf::utf8ToWide(ev.data["name"].get<std::string>());
      }
      if (ev.data.contains("mode") && ev.data["mode"].is_string()) {
        rec.mode = ev.data["mode"].get<std::string>();
        rec.external = (rec.mode == "external");
      }
      if (ev.data.contains("agentType") && ev.data["agentType"].is_string()) {
        rec.agent_type = utf::utf8ToWide(ev.data["agentType"].get<std::string>());
      } else if (rec.agent_type.empty() && ev.type == "subagent/catalog") {
        rec.agent_type = child_id.starts_with("fork-") ? L"fork" : L"subagent";
      }
      if (ev.data.contains("role") && ev.data["role"].is_string()) {
        rec.role_title = utf::utf8ToWide(ev.data["role"].get<std::string>());
      } else if (ev.data.contains("label") && ev.data["label"].is_string()) {
        rec.role_title = utf::utf8ToWide(ev.data["label"].get<std::string>());
      }
      if (ev.data.contains("prompt") && ev.data["prompt"].is_string()) {
        rec.prompt_preview = utf::utf8ToWide(collapsePreviewUtf8(ev.data["prompt"].get<std::string>(), 72));
      }
      if (ev.type == "subagent/end") {
        rec.running = false;
        rec.failed = safeJsonBool(ev.data, "isError", false) || ev.data.contains("error");
        std::string stop_reason = safeJsonStr(ev.data, "stopReason");
        if (stop_reason.empty() && ev.data.contains("reason") && ev.data["reason"].is_object()) {
          stop_reason = safeJsonStr(ev.data["reason"], "kind");
        }
        rec.last_turn_completed = (stop_reason == "completed");
        rec.ended_at_ms = ev.time_ms > 0 ? ev.time_ms : nowEpochMs();
        if (ev.data.contains("summary") && ev.data["summary"].is_string()) {
          rec.result_summary = utf::utf8ToWide(collapsePreviewUtf8(ev.data["summary"].get<std::string>(), 96));
        }
      }
    }
    return;
  }

  // 用户提问卡应答回写
  if (ev.type == "user-question/answer" && ev.data.is_object()) {
    std::string cid = safeJsonStr(ev.data, "callId");
    if (cid.empty()) cid = safeJsonStr(ev.data, "toolCallId");
    if (!cid.empty() && call_to_item_idx_.contains(cid)) {
      ToolCardProjector::attachQuestionAnswers(ev.data, raw_items_[call_to_item_idx_[cid]]);
    }
    return;
  }

  // 点赞/点踩反馈记录恢复（按 sessionId 归属隔离分叉会话，兼容嵌套 item 与平铺格式）
  if (ev.type == "feedback/message-put" && ev.data.is_object()) {
    if (!opts_.session_id.empty() && ev.data.contains("sessionId") && ev.data["sessionId"].is_string() &&
        ev.data["sessionId"].get_ref<const std::string&>() != opts_.session_id) {
      return;
    }
    const nlohmann::json& src =
        (ev.data.contains("item") && ev.data["item"].is_object()) ? ev.data["item"] : ev.data;
    const std::string mid = safeJsonStr(src, "messageId");
    std::string rating = safeJsonStr(src, "rating");
    if (rating.empty()) rating = safeJsonStr(src, "value");
    int fb = (rating == "positive" || rating == "up" || rating == "like" || rating == "1")
                 ? 1
                 : ((rating == "negative" || rating == "down" || rating == "dislike" || rating == "-1") ? -1 : 0);
    if (fb == 0 && src.is_object()) {
      const int64_t rnum = safeJsonInt(src, "rating", safeJsonInt(src, "value", 0));
      if (rnum > 0) fb = 1;
      else if (rnum < 0) fb = -1;
    }
    if (!mid.empty() && fb != 0) {
      feedback_by_msg_id_[mid] = fb;
      if (msg_id_to_turn_.contains(mid)) {
        const int t = msg_id_to_turn_[mid];
        turns_[t].feedback = fb;
        for (auto& it : raw_items_) {
          if (it.kind == ChatDisplayItem::Kind::TurnTail && it.turn == t) it.feedback = fb;
        }
      }
    }
    return;
  }
  if (ev.type == "feedback/message-delete" && ev.data.is_object()) {
    if (!opts_.session_id.empty() && ev.data.contains("sessionId") && ev.data["sessionId"].is_string() &&
        ev.data["sessionId"].get_ref<const std::string&>() != opts_.session_id) {
      return;
    }
    const std::string mid = safeJsonStr(ev.data, "messageId");
    feedback_by_msg_id_.erase(mid);
    if (msg_id_to_turn_.contains(mid)) {
      const int t = msg_id_to_turn_[mid];
      turns_[t].feedback = 0;
      for (auto& it : raw_items_) {
        if (it.kind == ChatDisplayItem::Kind::TurnTail && it.turn == t) it.feedback = 0;
      }
    }
    return;
  }

  // developer/message 事件映射为 ContextInjection（完整支持 ToolAddition/ToolRemoval 块与文本块）
  if (ev.type == "developer/message" && ev.data.is_object()) {
    last_event_was_steering_ = false;
    const nlohmann::json& mj = (ev.data.contains("message") && ev.data["message"].is_object())
                                   ? ev.data["message"]
                                   : ev.data;
    const llm::Message dmsg = llm::messageFromJson(mj);
    std::string full_text;
    std::vector<std::wstring> added_tools;
    std::vector<std::wstring> removed_tools;
    for (const auto& blk : dmsg.content) {
      if (blk.type == llm::ContentBlock::Type::Text && !blk.text.empty()) {
        if (!full_text.empty()) full_text.push_back('\n');
        full_text.append(blk.text);
      } else if (blk.type == llm::ContentBlock::Type::ToolAddition && !blk.tool_name.empty()) {
        added_tools.push_back(utf::utf8ToWide(blk.tool_name));
      } else if (blk.type == llm::ContentBlock::Type::ToolRemoval && !blk.tool_name.empty()) {
        removed_tools.push_back(utf::utf8ToWide(blk.tool_name));
      }
    }
    if (!full_text.empty() || !added_tools.empty() || !removed_tools.empty()) {
      const int dev_turn = in_turn_ ? cur_turn_ : 0;
      if (dev_turn > 0) turns_[dev_turn].has_process_evidence = true;
      ChatDisplayItem ci;
      ci.stable_id = (ev.seq << 16) | (event_local_id_++);
      ci.seq = ev.seq;
      ci.turn = dev_turn;
      ci.step = cur_step_;
      ci.kind = ChatDisplayItem::Kind::ContextInjection;
      if (dmsg.source.is_object()) {
        ci.setContextSource(dmsg.source);
        ci.context_form = safeJsonStr(dmsg.source, "form");
        if (ci.context_form == "notice") {
          ci.context_notice_summary = utf::utf8ToWide(safeJsonStr(dmsg.source, "summary"));
        }
      }
      if (full_text.empty() && (!added_tools.empty() || !removed_tools.empty())) {
        ci.context_role = "tool-update";
        ci.tool_additions = std::move(added_tools);
        ci.tool_removals = std::move(removed_tools);
        const size_t total = ci.tool_additions.size() + ci.tool_removals.size();
        if (total == 1) {
          if (!ci.tool_additions.empty()) {
            ci.title = trTextSub(tr, en, L"已添加工具：{name}", L"Added tool: {name}",
                                 L"{name}", ci.tool_additions.front());
          } else {
            ci.title = trTextSub(tr, en, L"已移除工具：{name}", L"Removed tool: {name}",
                                 L"{name}", ci.tool_removals.front());
          }
        } else {
          ci.title = trText(tr, en, L"工具已更新", L"Tools updated");
          if (!ci.tool_additions.empty() && !ci.tool_removals.empty()) {
            std::wstring sum = trText(tr, en, L"新增 {added} 个，移除 {removed} 个",
                                      L"{added} added, {removed} removed");
            sum = replaceWideToken(std::move(sum), L"{added}",
                                   std::to_wstring(ci.tool_additions.size()));
            ci.tool_summary = replaceWideToken(std::move(sum), L"{removed}",
                                               std::to_wstring(ci.tool_removals.size()));
          } else if (!ci.tool_additions.empty()) {
            ci.tool_summary = trTextSub(tr, en, L"新增 {count} 个", L"{count} added",
                                        L"{count}", std::to_wstring(ci.tool_additions.size()));
          } else {
            ci.tool_summary = trTextSub(tr, en, L"移除 {count} 个", L"{count} removed",
                                        L"{count}", std::to_wstring(ci.tool_removals.size()));
          }
        }
      } else {
        ci.context_role = "context";
        ci.title = trText(tr, en, L"上下文注入", L"Context injection");
        ci.tool_summary = utf::utf8ToWide(safeJsonStr(dmsg.source, "kind", "developer"));
        ci.body = utf::utf8ToWide(utf::capUtf8Prefix(full_text, 20000));
      }
      ci.collapsed = true;
      raw_items_.push_back(std::move(ci));
    }
    return;
  }

  // 用户消息、助手回复、工具调用与轮次结束委托分派
  if (ev.type == "user/message" && ev.data.is_object()) {
    if (ev.data.contains("source") && ev.data["source"].is_object()) {
      const auto& src = ev.data["source"];
      const std::string sk = safeJsonStr(src, "kind");
      // 同步推进 Goal 轮次计数
      if (sk == "goal" && active_goal_.has_value() &&
          safeJsonStr(src, "goalId") == active_goal_->id &&
          src.contains("round") && src["round"].is_number_integer()) {
        active_goal_->rounds_used = std::max(active_goal_->rounds_used, src["round"].get<int>());
      } else if (sk == "subagent-settled" || sk == "subagent-notification") {
        // 后台子代理结束通知同步更新子智能体面板完成态
        const std::string cid = safeJsonStr(src, "senderSessionId");
        if (auto it = subagent_idx_by_id_.find(cid); it != subagent_idx_by_id_.end() && it->second < spawned_subagents_.size()) {
          auto& rec = spawned_subagents_[it->second];
          rec.running = false;
          const std::string stop_reason = safeJsonStr(src, "stopReason");
          rec.failed = (stop_reason == "error");
          // 只有 completed 是正常完成；aborted/refusal/max-tokens/未知原因不得显示 Done。
          rec.last_turn_completed = (stop_reason == "completed");
          rec.ended_at_ms = ev.time_ms > 0 ? ev.time_ms : nowEpochMs();
          const std::string sum = safeJsonStr(src, "summary");
          if (!sum.empty()) rec.result_summary = utf::utf8ToWide(collapsePreviewUtf8(sum, 96));
        }
      }
    }
    handleUserMessageEvent(ev);
    return;
  }
  if ((ev.type == "assistant/attempt" || ev.type == "assistant/message") && ev.data.is_object()) {
    handleAssistantEvent(ev);
    return;
  }
  if (ev.type == "tool/call" && ev.data.is_object()) {
    handleToolCallEvent(ev);
    return;
  }
  if (ev.type == "tool/result" && ev.data.is_object()) {
    handleToolResultEvent(ev);
    return;
  }
  if (ev.type == "step/end") {
    const int t = (ev.data.is_object() && ev.data.contains("turn") && ev.data["turn"].is_number_integer())
                      ? ev.data["turn"].get<int>()
                      : cur_turn_;
    if (t != last_closed_turn_) {
      ++closed_turns_;
      last_closed_turn_ = t;
    }
    ++closed_steps_;
    open_step_.active = false;
    return;
  }
  if (ev.type == "turn/end") {
    handleTurnEndEvent(ev);
    return;
  }

  // 轮末交付文件与工作区变更补充
  if (ev.type == "deliverables/presented" && ev.data.is_object() &&
      ev.data.contains("files") && ev.data["files"].is_array()) {
    const int t = static_cast<int>(safeJsonInt(ev.data, "turn", cur_turn_));
    for (const auto& f : ev.data["files"]) {
      if (!f.is_object()) continue;
      const std::string raw_p = safeJsonStr(f, "path");
      if (raw_p.empty()) continue;
      const std::string rel_p = stripWorkspacePrefixUtf8(raw_p, opts_.workspace_utf8);
      DeliverableFileItem dfi;
      dfi.path = utf::utf8ToWide(rel_p);
      const std::string custom_title = safeJsonStr(f, "title");
      if (!custom_title.empty()) {
        dfi.filename = utf::utf8ToWide(custom_title);
      } else {
        std::filesystem::path fp(dfi.path);
        dfi.filename = fp.filename().wstring();
        if (dfi.filename.empty()) dfi.filename = dfi.path;
      }
      dfi.description = utf::utf8ToWide(safeJsonStr(f, "description"));
      turns_[t].deliverables.push_back(std::move(dfi));
    }
    return;
  }

  if (ev.type == "permission/preset" && ev.data.is_object() &&
      ev.data.contains("preset") && ev.data["preset"].is_string()) {
    const std::string p = ev.data["preset"].get<std::string>();
    if (p == "read-only" || p == "workspace-write" || p == "danger-full-access" || p == "auto") {
      permission_preset_ = p;
    }
    return;
  }

  if (ev.type == "sandbox/mode" && ev.data.is_object() &&
      ev.data.contains("mode") && ev.data["mode"].is_string()) {
    const std::string m = ev.data["mode"].get<std::string>();
    if (m == "read-only" || m == "workspace-write" || m == "danger-full-access") {
      // permission/preset="auto" 搭配 sandbox/mode="danger-full-access" 时保留 auto 身份
      if (!(permission_preset_ == "auto" && m == "danger-full-access")) {
        permission_preset_ = m;
      }
    }
    return;
  }

  if (ev.type == "environment/change" && ev.data.is_object() && ev.data.contains("id") &&
      ev.data["id"].is_string()) {
    followed_environment_id_ = ev.data["id"].get<std::string>();
    return;
  }

  if (ev.type == "workspace-root/change" && ev.data.is_object()) {
    nlohmann::json rec_data = ev.data;
    if (ev.time_ms > 0 && !rec_data.contains("timestampMs")) rec_data["timestampMs"] = ev.time_ms;
    plugin_records_.emplace_back(ev.type, std::move(rec_data));
    // 仅读取 host 对象，缺失时视为本机工作目录
    if (ev.data.contains("host") && ev.data["host"].is_object()) {
      const auto& host_obj = ev.data["host"];
      // 旧 DSH-N 事件把 ssh:// 身份写进 host 坐标；投影前只在内存归一化，不回写日志。
      environment_id_ = agent::exec_host_policy::normalizeExecutionHostId(safeJsonStr(host_obj, "id"));
      environment_cwd_ = agent::exec_host_policy::normalizeExecutionHostCwd(safeJsonStr(host_obj, "cwd"));
    } else {
      environment_id_.clear();
      environment_cwd_.clear();
    }
    return;
  }

  if (ev.type == "workspace/changes" && ev.data.is_object() &&
      ev.data.contains("changes") && ev.data["changes"].is_array()) {
    const int t = static_cast<int>(safeJsonInt(ev.data, "turn", cur_turn_));
    for (const auto& ch : ev.data["changes"]) {
      if (!ch.is_object()) continue;
      const std::string raw_p = safeJsonStr(ch, "path");
      if (raw_p.empty()) continue;
      const std::wstring rel_w = utf::utf8ToWide(stripWorkspacePrefixUtf8(raw_p, opts_.workspace_utf8));
      auto& cf = turns_[t].changed_files[rel_w];
      cf.rel_path = rel_w;
      cf.language = guessEditorLanguage(rel_w);
      cf.added = std::max(cf.added, static_cast<int>(safeJsonInt(ch, "added", 0)));
      cf.removed = std::max(cf.removed, static_cast<int>(safeJsonInt(ch, "removed", 0)));
      const std::string kind = safeJsonStr(ch, "kind");
      if (kind == "added" || kind == "created") cf.is_new = true;
      if (kind == "deleted" || kind == "removed") cf.is_deleted = true;
    }
    return;
  }

  if (compat::isPluginRecordType(ev.type) || ev.type == "action-cards/decision" ||
      ev.type == "session/end-seed") {
    // 仅采纳 ignorable=true 且 sourceId 匹配当前会话的侧边对话记录
    if (ev.type == compat::kSidechatForkedRecordType && ev.ignorable && ev.data.is_object()) {
      const std::string src_id = safeJsonStr(ev.data, "sourceId");
      const std::string child_id = safeJsonStr(ev.data, "childId");
      if (!child_id.empty() && (opts_.session_id.empty() || src_id == opts_.session_id)) {
        if (std::find(side_conversation_ids_.begin(), side_conversation_ids_.end(), child_id) ==
            side_conversation_ids_.end()) {
          side_conversation_ids_.push_back(child_id);
        }
      }
    }
    // 透传原始事件毫秒时间戳与决策 seq，确保历史会话重载后时间线耗时、卡片序列号与 fork 边界完整恢复
    nlohmann::json rec_data = ev.data;
    if (ev.time_ms > 0 && rec_data.is_object() && !rec_data.contains("timestampMs")) {
      rec_data["timestampMs"] = ev.time_ms;
    }
    if (ev.type == "action-cards/decision" && ev.seq > 0 && rec_data.is_object()) {
      rec_data["__seq"] = ev.seq;
    }
    plugin_records_.emplace_back(ev.type, std::move(rec_data));
    return;
  }

  (void)ptc_agg_.feed(ev, opts_.workspace_utf8, en, cur_turn_, cur_step_,
                      opts_.include_trajectory ? &traj_proj_ : nullptr, session_todos_);
}

}  // namespace dsh::ui
