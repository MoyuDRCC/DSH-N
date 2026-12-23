#include "ui/model/session_projector.h"

#include "base/utf.h"
#include "llm/types.h"

#include <algorithm>
#include <sstream>

namespace dsh::ui {

namespace {

std::string flattenOneLine(std::string_view s, size_t cap) {
  const std::string safe_prefix = utf::capUtf8Prefix(s, cap * 4 + 32);
  return utf::truncateUtf8Safe(safe_prefix, cap, "…");
}

// 从未落盘的 assistant/attempt 流中恢复思考链与正文片段，供中断/报错现场重建
void extractStreamAttemptText(const nlohmann::json& stream, std::string& out_reasoning, std::string& out_text) {
  out_reasoning.clear();
  out_text.clear();
  if (!stream.is_array()) return;
  for (const auto& rec : stream) {
    if (!rec.is_object()) continue;
    const std::string rtype = safeJsonStr(rec, "type");
    if ((rtype == "text-chunks" || rtype == "reasoning-chunks") &&
        rec.contains("texts") && rec["texts"].is_array()) {
      std::string& dst = (rtype == "reasoning-chunks") ? out_reasoning : out_text;
      for (const auto& s : rec["texts"]) {
        if (s.is_string() && dst.size() < 65536) dst.append(s.get_ref<const std::string&>());
      }
    } else if (rtype == "chunk" && rec.contains("chunk") && rec["chunk"].is_object()) {
      const auto& ch = rec["chunk"];
      const std::string ctype = safeJsonStr(ch, "type");
      if ((ctype == "text-delta" || ctype == "reasoning-delta") && ch.contains("text") && ch["text"].is_string()) {
        std::string& dst = (ctype == "reasoning-delta") ? out_reasoning : out_text;
        if (dst.size() < 65536) dst.append(ch["text"].get_ref<const std::string&>());
      }
    }
  }
}

const nlohmann::json* findEventUsageJson(const nlohmann::json& data) {
  if (!data.is_object()) return nullptr;
  if (data.contains("usage") && data["usage"].is_object()) return &data["usage"];
  if (data.contains("stream") && data["stream"].is_array()) {
    const auto& arr = data["stream"];
    for (auto it = arr.rbegin(); it != arr.rend(); ++it) {
      if (!it->is_object() || safeJsonStr(*it, "type") != "chunk") continue;
      if (it->contains("chunk") && (*it)["chunk"].is_object()) {
        const auto& ch = (*it)["chunk"];
        if (safeJsonStr(ch, "type") == "usage" && ch.contains("usage") && ch["usage"].is_object()) {
          return &ch["usage"];
        }
      }
    }
  }
  return nullptr;
}

// 拆分用户消息中的前置 > 引用文本块与正文内容
void splitLeadingQuoteBlock(std::string_view src, std::string& out_quote, std::string& out_body) {
  out_quote.clear();
  out_body.clear();
  std::istringstream iss{std::string(src)};
  std::string line;
  bool in_quote = true;
  bool saw_quote = false;
  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (in_quote && (line == ">" || line.starts_with("> "))) {
      saw_quote = true;
      if (!out_quote.empty()) out_quote.push_back('\n');
      if (line.size() > 2) out_quote.append(line.substr(2));
      continue;
    }
    if (in_quote && saw_quote && line.empty()) {
      in_quote = false;
      continue;
    }
    in_quote = false;
    if (!out_body.empty()) out_body.push_back('\n');
    out_body.append(line);
  }
  if (!saw_quote) {
    out_quote.clear();
    out_body = std::string(src);
  }
}

// 将技能名批次裁剪到最近的无边界 run：仅保留最后一个边界之后的直接用户/引导消息
void trimSkillBatchToBoundary(const std::vector<ChatDisplayItem>& raw_items, std::vector<size_t>& batch) {
  size_t last_boundary = SIZE_MAX;
  for (size_t i = raw_items.size(); i-- > 0;) {
    const auto k = raw_items[i].kind;
    if (k != ChatDisplayItem::Kind::User && k != ChatDisplayItem::Kind::Steering &&
        k != ChatDisplayItem::Kind::ContextInjection) {
      last_boundary = i;
      break;
    }
  }
  batch.erase(std::remove_if(batch.begin(), batch.end(), [&](size_t idx) {
    return idx >= raw_items.size() ||
           (raw_items[idx].kind != ChatDisplayItem::Kind::User &&
            raw_items[idx].kind != ChatDisplayItem::Kind::Steering) ||
           (last_boundary != SIZE_MAX && idx <= last_boundary);
  }), batch.end());
}

// 按模型路由维度累加单轮输入、缓存命中、输出与思考 Token 明细
void accumulateTurnRouteUsage(TurnUsageBreakdown& ub,
                              const std::string& provider,
                              const std::string& model,
                              int64_t in_t,
                              int64_t cr_t,
                              int64_t cw_t,
                              int64_t out_t,
                              int64_t rs_t) {
  ub.uncached_input += in_t;
  ub.cache_read += cr_t;
  ub.cache_write += cw_t;
  ub.output += out_t;
  ub.reasoning += rs_t;
  const int64_t billed_in = ub.uncached_input + ub.cache_read + ub.cache_write;
  ub.total_tokens = billed_in + ub.output;
  ub.cache_hit_percent = billed_in > 0
                             ? static_cast<int>(std::min<int64_t>(100, (ub.cache_read * 100 + billed_in / 2) / billed_in))
                             : 0;

  const std::wstring pw = utf::utf8ToWide(provider);
  const std::wstring mw = utf::utf8ToWide(model.empty() ? "model" : model);
  for (auto& r : ub.routes) {
    if (r.provider == pw && r.model == mw) {
      ++r.requests;
      r.uncached_input += in_t;
      r.cache_read += cr_t;
      r.cache_write += cw_t;
      r.output += out_t;
      r.reasoning += rs_t;
      return;
    }
  }
  TurnModelUsageItem route;
  route.provider = pw;
  route.model = mw;
  route.requests = 1;
  route.uncached_input = in_t;
  route.cache_read = cr_t;
  route.cache_write = cw_t;
  route.output = out_t;
  route.reasoning = rs_t;
  ub.routes.push_back(std::move(route));
}

}  // namespace

bool isContinuableFailureCode(std::string_view code) noexcept {
  return code == "RATE_LIMIT" || code == "SERVER" || code == "TIMEOUT" ||
         code == "TRANSPORT" || code == "EMPTY_RESPONSE" ||
         code == "STREAM_CLOSED" || code == "INVALID_TOOL_ARGUMENTS";
}

std::wstring formatFailureMessage(std::string_view code, std::string_view raw_message, bool english) {
  if (code == "ACCOUNT_SIGNED_OUT") {
    return english ? L"Stopped because you signed out of DeepSeek."
                   : L"任务已因退出 DeepSeek 登录而停止。";
  }
  if (code == "INTERRUPTED") {
    return english ? L"The DSH process exited before this turn finished."
                   : L"DSH 进程在本轮完成前退出（例如被强制结束、崩溃或关闭超时），重新启动后本轮已中止。未完成的工具调用结果未知。";
  }
  if (code == "ACCOUNT_SIGN_IN_REQUIRED") {
    return english ? L"Sign in to DeepSeek and make sure the endpoint supports account authentication."
                   : L"请先登录 DeepSeek，并确认请求地址支持账号认证。";
  }
  if (code == "ACCOUNT_EXPIRED") {
    return english ? L"Session expired. Please sign in to DeepSeek again."
                   : L"登录信息已失效，请重新登录 DeepSeek。";
  }
  if (code == "QUOTA" || code == "ACCOUNT_QUOTA") {
    return english ? L"Quota exceeded for this request" : L"当前请求的额度已用尽";
  }
  // 脱敏 AUTH 原始错误，防止服务端回显 API 密钥或令牌片段（对齐原版 displayFailure）
  if (code == "AUTH") {
    return english ? L"Invalid API key" : L"API 密钥无效";
  }
  return utf::utf8ToWide(raw_message);
}

void SessionViewProjector::handleUserMessageEvent(const compat::SessionEvent& ev) {
  const bool en = opts_.english;
  const nlohmann::json& msg_json = (ev.data.contains("message") && ev.data["message"].is_object())
                                       ? ev.data["message"]
                                       : ev.data;
  const llm::Message msg = llm::messageFromJson(msg_json);
  std::string src_kind = safeJsonStr(msg.source, "kind", "user");
  const bool is_append_surface = !std::holds_alternative<compat::SurfaceReplace>(ev.surface_op) &&
                                 !(std::holds_alternative<bool>(ev.surface_op) && !std::get<bool>(ev.surface_op));
  continuation_.onUserMessage(is_append_surface, src_kind, !msg.content.empty());

  std::string full_text;
  std::vector<UserAttachmentItem> atts;
  for (const auto& blk : msg.content) {
    if (blk.type == llm::ContentBlock::Type::Text && !blk.text.empty()) {
      if (!full_text.empty()) full_text.push_back('\n');
      full_text.append(blk.text);
    } else if (blk.type == llm::ContentBlock::Type::Image) {
      UserAttachmentItem att;
      att.type = UserAttachmentItem::Type::Image;
      att.attachment_id = blk.image_hash;
      att.file_name = utf::utf8ToWide(blk.file_name);
      att.media_type = utf::utf8ToWide(blk.image_media_type);
      att.bytes = blk.file_bytes;
      att.image_width = blk.image_width;
      att.image_height = blk.image_height;
      atts.push_back(std::move(att));
    } else if (blk.type == llm::ContentBlock::Type::File) {
      UserAttachmentItem att;
      att.type = UserAttachmentItem::Type::File;
      att.attachment_id = blk.image_hash;
      att.file_name = utf::utf8ToWide(blk.file_name.empty() ? "attachment" : blk.file_name);
      att.media_type = utf::utf8ToWide(blk.image_media_type);
      att.bytes = blk.file_bytes;
      atts.push_back(std::move(att));
    }
  }

  // 1) 压缩替换检查点（compact-checkpoint）：原位生成可点击预览摘要的压缩分隔条
  if (src_kind == "compact-checkpoint" || src_kind == "compaction-summary" ||
      std::holds_alternative<compat::SurfaceReplace>(ev.surface_op)) {
    std::string cid = safeJsonStr(msg.source, "compactionId");
    std::string cmd_id = safeJsonStr(msg.source, "sourceCommandId");
    auto& crec = compactions_[cid.empty() ? std::to_string(ev.seq) : cid];
    crec.emitted = true;
    if (!cid.empty()) {
      for (auto& it : raw_items_) {
        if (it.kind == ChatDisplayItem::Kind::Compaction && !it.tool_done && it.call_id == cid) {
          it.call_id = "__drop_compaction__";
        }
      }
    }
    if (!cmd_id.empty()) crec.manual = true;
    if (crec.summary_utf8.empty()) crec.summary_utf8 = full_text;

    ChatDisplayItem ci;
    ci.stable_id = (ev.seq << 16) | (event_local_id_++);
    ci.seq = ev.seq;
    ci.turn = in_turn_ ? cur_turn_ : 0;
    ci.kind = ChatDisplayItem::Kind::Compaction;
    ci.tool_done = true;
    ci.manual_compaction = crec.manual;
    ci.shadowed_event_count = crec.shadowed_count;
    ci.shadowed_tokens = crec.shadowed_tokens;
    ci.compaction_summary_utf8 = crec.summary_utf8;
    ci.title = en ? L"compact" : L"上下文已压缩";
    ci.body = utf::utf8ToWide(collapsePreviewUtf8(crec.summary_utf8, 120));
    ci.timestamp_label = formatTimestampLabel(ev.time_ms, en);
    ci.collapsed = false;
    raw_items_.push_back(std::move(ci));
    return;
  }

  // 2) 引用与技能上下文修饰：回填至紧邻的上一条人类输入气泡，同时按原版保留对应的上下文注入/跨会话召回行
  if (src_kind == "session-reference") {
    std::wstring joined_labels;
    if (msg.source.is_object() && msg.source.contains("labels") && msg.source["labels"].is_array()) {
      for (const auto& lb : msg.source["labels"]) {
        if (!lb.is_string()) continue;
        const std::wstring lbw = utf::utf8ToWide(lb.get<std::string>());
        if (last_human_item_idx_ < raw_items_.size() && last_human_turn_ == cur_turn_) {
          raw_items_[last_human_item_idx_].reference_labels.push_back(lbw);
        }
        if (!joined_labels.empty()) joined_labels += L", ";
        joined_labels += lbw;
      }
    }
    turns_[cur_turn_].has_process_evidence = true;
    ChatDisplayItem ci;
    ci.stable_id = (ev.seq << 16) | (event_local_id_++);
    ci.seq = ev.seq;
    ci.turn = cur_turn_;
    ci.step = cur_step_;
    ci.kind = ChatDisplayItem::Kind::ContextInjection;
    ci.context_role = "recall";
    ci.context_form = safeJsonStr(msg.source, "form", "recall");
    if (msg.source.is_object()) {
      ci.setContextSource(msg.source);
      if (ci.context_form == "notice") {
        ci.context_notice_summary = utf::utf8ToWide(safeJsonStr(msg.source, "summary"));
      }
    }
    ci.title = en ? L"Session recall" : L"跨会话召回";
    ci.tool_summary = joined_labels.empty() ? L"session-reference" : joined_labels;
    ci.body = utf::utf8ToWide(utf::capUtf8Prefix(full_text, 20000));
    ci.collapsed = true;
    raw_items_.push_back(std::move(ci));
    return;
  }
  if (src_kind == "skill-invocation") {
    std::string sname = safeJsonStr(msg.source, "skillName");
    if (sname.empty()) sname = safeJsonStr(msg.source, "name");
    if (!sname.empty()) {
      // 对齐原版无边界 run：skill-invocation 回填到同一批次内每条直接用户/引导消息；
      // 任一非消息、非上下文节点都会截断批次。
      trimSkillBatchToBoundary(raw_items_, skill_batch_human_indices_);
      const std::wstring wide_name = utf::utf8ToWide(sname);
      for (size_t idx : skill_batch_human_indices_) {
        auto& names = raw_items_[idx].skill_names;
        if (std::find(names.begin(), names.end(), wide_name) == names.end()) names.push_back(wide_name);
      }
    }
    turns_[cur_turn_].has_process_evidence = true;
    ChatDisplayItem ci;
    ci.stable_id = (ev.seq << 16) | (event_local_id_++);
    ci.seq = ev.seq;
    ci.turn = cur_turn_;
    ci.step = cur_step_;
    ci.kind = ChatDisplayItem::Kind::ContextInjection;
    ci.context_role = "context";
    ci.context_form = safeJsonStr(msg.source, "form");
    if (msg.source.is_object()) {
      ci.setContextSource(msg.source);
      if (ci.context_form == "notice") {
        ci.context_notice_summary = utf::utf8ToWide(safeJsonStr(msg.source, "summary"));
      }
    }
    ci.title = en ? L"Context injection" : L"上下文注入";
    ci.tool_summary = utf::utf8ToWide(sname.empty() ? std::string{"skill-invocation"} : sname);
    ci.body = utf::utf8ToWide(utf::capUtf8Prefix(full_text, 20000));
    ci.collapsed = true;
    raw_items_.push_back(std::move(ci));
    return;
  }

  std::string_view tv = full_text;
  while (!tv.empty() && (tv.front() == ' ' || tv.front() == '\t' || tv.front() == '\r' || tv.front() == '\n')) {
    tv.remove_prefix(1);
  }
  const bool is_im_source = (src_kind == "im");
  const bool is_synthetic =
      (src_kind != "user" && src_kind != "steering" && !is_im_source) ||
      src_kind == "todo-reminder" || src_kind == "latest-reminder" ||
      src_kind == "plugin-reference" || src_kind == "time-context" ||
      tv.starts_with("<system-reminder>") ||
      tv.starts_with("<context-") ||
      tv.starts_with("Time sampled while preparing turn ");

  if (is_synthetic) {
    // 轮首非人类唤醒通知（定时任务、子代理完成通知、目标推进、团队/后台任务、自动续跑/重试续写）渲染为 TurnTrigger；
    // 需用 !has_assistant_activity && cur_step_ <= 1 判定，避免 Step 1 前置 system/runtime-context 注入误伤
    const bool wakes_turn = !turns_[cur_turn_].has_turn_opener &&
                            !turns_[cur_turn_].has_assistant_activity && cur_step_ <= 1 &&
                            (src_kind == "retry" || src_kind == "schedule" || src_kind == "job" ||
                             src_kind == "subagent" || src_kind == "subagent-settled" || src_kind == "subagent-notification" ||
                             src_kind == "agent-message" || src_kind == "team-message" ||
                             src_kind == "tool-jobs" || src_kind == "cordis-host-runner" ||
                             src_kind == "goal" || src_kind == "team" ||
                             src_kind == "session-auto-resume" ||
                             src_kind == "continuation" || src_kind == "continue" || src_kind == "github" ||
                             src_kind == "webhook" || src_kind == "plugin" || src_kind == "request") &&
                            (src_kind != "retry" || full_text.empty());
    if (wakes_turn) {
      turns_[cur_turn_].has_turn_opener = true;
      ChatDisplayItem ti;
      ti.stable_id = (ev.seq << 16) | (event_local_id_++);
      ti.seq = ev.seq;
      ti.turn = cur_turn_;
      ti.kind = ChatDisplayItem::Kind::TurnTrigger;
      ti.tool_name = utf::utf8ToWide(src_kind);
      ti.trigger_stop_reason = safeJsonStr(msg.source, "stopReason");
      ti.trigger_sender_session_id = safeJsonStr(msg.source, "senderSessionId");
      ti.title = (src_kind == "subagent-settled")
                     ? formatSubagentSettledTitle(ti.trigger_stop_reason, en)
                     : formatTurnTriggerTitle(src_kind, en);
      if (!full_text.empty()) {
        ti.body = utf::utf8ToWide(utf::capUtf8Prefix(full_text, 16384));
      }
      ti.timestamp_label = formatTimestampLabel(ev.time_ms, en);
      ti.collapsed = false;
      const std::string fallback_preview = utf::wideToUtf8(ti.title);
      raw_items_.push_back(std::move(ti));
      if (turns_[cur_turn_].prompt_preview.empty()) {
        turns_[cur_turn_].prompt_preview = collapsePreviewUtf8(full_text.empty() ? fallback_preview : full_text, 50);
      }
      return;
    }

    last_event_was_steering_ = false;
    turns_[cur_turn_].has_process_evidence = true;
    ChatDisplayItem ci;
    ci.stable_id = (ev.seq << 16) | (event_local_id_++);
    ci.seq = ev.seq;
    ci.turn = cur_turn_;
    ci.step = cur_step_;
    ci.kind = ChatDisplayItem::Kind::ContextInjection;
    ci.context_role = "context";
    if (msg.source.is_object()) {
      ci.setContextSource(msg.source);
      ci.context_form = safeJsonStr(msg.source, "form");
      if (ci.context_form == "notice") {
        ci.context_notice_summary = utf::utf8ToWide(safeJsonStr(msg.source, "summary"));
      }
    }
    ci.title = en ? L"Context injection" : L"上下文注入";
    // 对齐原版 event-projection.ts：agent-instructions 展示逗号拼接的文件路径，其余保留来源标识
    std::wstring producer_lbl = utf::utf8ToWide(src_kind);
    if (src_kind == "agent-instructions" && msg.source.is_object()) {
      std::wstring paths_joined;
      if (msg.source.contains("changes") && msg.source["changes"].is_array()) {
        for (const auto& ch : msg.source["changes"]) {
          if (!ch.is_object()) continue;
          const std::string p = stripWorkspacePrefixUtf8(safeJsonStr(ch, "path"), opts_.workspace_utf8);
          if (p.empty()) continue;
          if (!paths_joined.empty()) paths_joined += L", ";
          paths_joined += utf::utf8ToWide(p);
        }
      } else if (msg.source.contains("sections") && msg.source["sections"].is_array()) {
        for (const auto& sec : msg.source["sections"]) {
          if (!sec.is_object()) continue;
          std::string nm = safeJsonStr(sec, "name");
          if (nm.starts_with("agents-md:")) nm.erase(0, 10);
          const std::string p = stripWorkspacePrefixUtf8(nm, opts_.workspace_utf8);
          if (p.empty()) continue;
          if (!paths_joined.empty()) paths_joined += L", ";
          paths_joined += utf::utf8ToWide(p);
        }
      }
      if (!paths_joined.empty()) producer_lbl = std::move(paths_joined);
    }
    ci.tool_summary = std::move(producer_lbl);
    ci.body = utf::utf8ToWide(utf::capUtf8Prefix(full_text, 20000));
    ci.collapsed = true;
    raw_items_.push_back(std::move(ci));
    return;
  }

  if (full_text.empty() && atts.empty()) return;

  auto& ta = turns_[cur_turn_];
  // 仅当本轮已有模型活动/已进入第2步/由非人类唤醒触发/显式 steering 来源时，才将后续用户消息判定为 Steering（避免 Step 1 上下文注入误伤）
  const bool is_steering =
      ta.has_turn_opener &&
      (ta.has_assistant_activity || cur_step_ > 1 || !ta.has_human_opener || src_kind == "steering");
  if (!is_steering) {
    ta.has_turn_opener = true;
    ta.has_human_opener = true;
    max_human_turn_ = std::max(max_human_turn_, cur_turn_);
    last_event_was_steering_ = false;
  } else {
    turn_facts_[cur_turn_].has_steering = true;
    ta.has_post_prose_block = true;
  }

  std::string quote_part;
  std::string body_part;
  splitLeadingQuoteBlock(full_text, quote_part, body_part);

  if (first_user_title_.empty() && !body_part.empty()) {
    first_user_title_ = flattenOneLine(body_part, 64);
  }
  if (ta.prompt_preview.empty()) {
    ta.prompt_preview = collapsePreviewUtf8(body_part.empty() ? full_text : body_part, 50);
  }

  ChatDisplayItem item;
  item.stable_id = (ev.seq << 16) | (event_local_id_++);
  item.seq = ev.seq;
  item.end_seq = ev.seq;
  item.turn = cur_turn_;
  item.step = cur_step_;
  if (is_im_source) {
    item.reference_labels.push_back(L"IM");
  }
  item.kind = is_steering ? ChatDisplayItem::Kind::Steering : ChatDisplayItem::Kind::User;
  if (is_steering) {
    item.steering_batch_start = !last_event_was_steering_;
    last_event_was_steering_ = true;
  }
  item.title = is_steering ? (en ? L"Follow-up" : L"追加引导") : (en ? L"User" : L"用户");
  item.quoted_text = utf::utf8ToWide(quote_part);
  item.body = utf::utf8ToWide(body_part);
  item.attachments = std::move(atts);
  item.timestamp_label = formatTimestampLabel(ev.time_ms > 0 ? ev.time_ms : ta.start_ms, en);
  item.collapsed = false;

  // 新加入的直接消息继承当前无边界批次已注入的技能名，使整批消息共享同一技能集合
  trimSkillBatchToBoundary(raw_items_, skill_batch_human_indices_);
  for (size_t idx : skill_batch_human_indices_) {
    for (const auto& name : raw_items_[idx].skill_names) {
      if (std::find(item.skill_names.begin(), item.skill_names.end(), name) == item.skill_names.end()) {
        item.skill_names.push_back(name);
      }
    }
  }
  const size_t item_idx = raw_items_.size();
  last_human_item_idx_ = item_idx;
  last_human_turn_ = cur_turn_;
  skill_batch_human_indices_.push_back(item_idx);
  raw_items_.push_back(std::move(item));
}

void SessionViewProjector::handleAssistantEvent(const compat::SessionEvent& ev) {
  const bool en = opts_.english;
  const bool is_msg = (ev.type == "assistant/message");
  if (is_msg && ev.data.contains("turn") && ev.data["turn"].is_number_integer()) {
    cur_turn_ = ev.data["turn"].get<int>();
  }
  const int turn_num = is_msg ? cur_turn_ : static_cast<int>(safeJsonInt(ev.data, "turn", cur_turn_));
  const int step_num = static_cast<int>(safeJsonInt(ev.data, "step", cur_step_));
  int64_t step_out_tokens = -1;

  std::string msg_provider = open_step_.provider.empty() ? active_provider_ : open_step_.provider;
  std::string msg_model = open_step_.model.empty() ? active_model_ : open_step_.model;
  if (ev.data.contains("message") && ev.data["message"].is_object() &&
      ev.data["message"].contains("source") && ev.data["message"]["source"].is_object()) {
    const auto& ms = ev.data["message"]["source"];
    msg_provider = safeJsonStr(ms, "provider", msg_provider);
    msg_model = safeJsonStr(ms, "model", msg_model);
  }

  if (const auto* u = findEventUsageJson(ev.data)) {
    const int64_t in_t = std::max<int64_t>(0, safeJsonInt(*u, "inputTokens", 0));
    const int64_t out_t = std::max<int64_t>(0, safeJsonInt(*u, "outputTokens", 0));
    const int64_t cr_t = std::max<int64_t>(0, safeJsonInt(*u, "cacheReadTokens", 0));
    const int64_t cw_t = std::max<int64_t>(0, safeJsonInt(*u, "cacheWriteTokens", 0));
    const int64_t rs_t = std::max<int64_t>(0, safeJsonInt(*u, "reasoningTokens", 0));
    step_out_tokens = out_t;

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

    if (is_msg) {
      accumulateTurnRouteUsage(turns_[turn_num].usage, msg_provider, msg_model,
                               in_t, cr_t, cw_t, out_t, rs_t);
    }
  }

  if (!is_msg) {
    continuation_.onAssistantAttempt();
    if (ev.data.contains("stream")) {
      if (open_step_.active && open_step_.turn == turn_num && open_step_.step == step_num &&
          open_step_.first_token_ms < 0) {
        open_step_.first_token_ms = llm::extractStreamFirstTokenMs(ev.data["stream"]);
      }
      pending_attempt_.active = true;
      pending_attempt_.turn = turn_num;
      pending_attempt_.step = step_num;
      pending_attempt_.seq = ev.seq;
      extractStreamAttemptText(ev.data["stream"], pending_attempt_.reasoning_utf8, pending_attempt_.text_utf8);
    }
    return;
  }

  // 正式 assistant/message 落盘，清空未结算 attempt 缓存并标记本步重试已成功完成
  continuation_.onStepOrAssistantMessage();
  last_event_was_steering_ = false;
  {
    const uint64_t step_key = (static_cast<uint64_t>(std::max(0, turn_num)) << 32) |
                              static_cast<uint64_t>(std::max(0, step_num));
    if (auto rit = retry_step_to_idx_.find(step_key);
        rit != retry_step_to_idx_.end() && rit->second < raw_items_.size()) {
      raw_items_[rit->second].retry_state = ChatDisplayItem::RetryState::Completed;
    }
  }
  pending_attempt_ = PendingAttemptState{};
  if (open_step_.active && open_step_.turn == turn_num && open_step_.step == step_num) {
    if (ev.time_ms > 0 && open_step_.start_ms > 0) {
      stats_.llm_ms += std::max<int64_t>(0, ev.time_ms - open_step_.start_ms);
    }
    int64_t first_tok = open_step_.first_token_ms;
    if (first_tok < 0 && ev.data.contains("firstTokenMs") && ev.data["firstTokenMs"].is_number_integer()) {
      first_tok = ev.data["firstTokenMs"].get<int64_t>();
    }
    if (first_tok < 0 && ev.data.contains("stream")) {
      first_tok = llm::extractStreamFirstTokenMs(ev.data["stream"]);
    }
    if (first_tok > 0) {
      if (open_step_.start_ms > 0) {
        stats_.ttft_ms += std::max<int64_t>(0, first_tok - open_step_.start_ms);
        ++stats_.ttft_steps;
      }
      if (step_out_tokens >= 0 && ev.time_ms >= first_tok) {
        stats_.decode_ms += (ev.time_ms - first_tok);
        stats_.decode_tokens += step_out_tokens;
      }
    }
    open_step_.active = false;
  }

  if (ev.time_ms > 0) {
    turns_[turn_num].end_ms = std::max(turns_[turn_num].end_ms, ev.time_ms);
  }
  turns_[turn_num].has_assistant_activity = true;

  const nlohmann::json& mj = (ev.data.contains("message") && ev.data["message"].is_object())
                                 ? ev.data["message"]
                                 : ev.data;
  const llm::Message msg = llm::messageFromJson(mj);
  if (!msg.id.empty()) {
    turns_[turn_num].last_assistant_msg_id = msg.id;
    msg_id_to_turn_[msg.id] = turn_num;
    if (feedback_by_msg_id_.contains(msg.id)) {
      turns_[turn_num].feedback = feedback_by_msg_id_[msg.id];
    }
  }
  if (safeJsonStr(ev.data, "finishReason") == "length") {
    turns_[turn_num].hit_max_tokens = true;
  }
  const bool is_interrupted = safeJsonBool(ev.data, "interrupted", false);

  bool msg_has_non_ws_text = false;
  bool msg_has_non_text_block = false;
  for (const auto& blk : msg.content) {
    if (blk.type == llm::ContentBlock::Type::Reasoning) {
      msg_has_non_text_block = true;
      // 剥离前置 <signature>...</signature> 签名块（对齐原版 reasoning-text.ts）
      std::string cleaned_reasoning = blk.text;
      while (true) {
        size_t sb = 0;
        while (sb < cleaned_reasoning.size() &&
               (cleaned_reasoning[sb] == ' ' || cleaned_reasoning[sb] == '\t' ||
                cleaned_reasoning[sb] == '\r' || cleaned_reasoning[sb] == '\n')) {
          ++sb;
        }
        if (cleaned_reasoning.compare(sb, 11, "<signature>") != 0) break;
        const size_t sc = cleaned_reasoning.find("</signature>", sb + 11);
        if (sc == std::string::npos) {
          cleaned_reasoning.clear();
          break;
        }
        cleaned_reasoning.erase(0, sc + 12);
      }
      {
        size_t lb = 0;
        while (lb < cleaned_reasoning.size() &&
               (cleaned_reasoning[lb] == ' ' || cleaned_reasoning[lb] == '\t' ||
                cleaned_reasoning[lb] == '\r' || cleaned_reasoning[lb] == '\n')) {
          ++lb;
        }
        if (lb > 0) cleaned_reasoning.erase(0, lb);
      }
      if (cleaned_reasoning.empty()) continue;
      turns_[turn_num].has_process_evidence = true;
      ChatDisplayItem item;
      item.stable_id = (ev.seq << 16) | (event_local_id_++);
      item.seq = ev.seq;
      item.turn = turn_num;
      item.step = step_num;
      item.kind = ChatDisplayItem::Kind::Reasoning;
      item.title = en ? L"Think" : L"思考";
      // 对齐原版 ReasoningRow：取首个非空行并剥离 Markdown 粗体标记 **
      std::string first_ln;
      {
        size_t pos = 0;
        while (pos < cleaned_reasoning.size()) {
          size_t eol = cleaned_reasoning.find('\n', pos);
          if (eol == std::string::npos) eol = cleaned_reasoning.size();
          std::string_view sv(cleaned_reasoning.data() + pos, eol - pos);
          while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) sv.remove_prefix(1);
          while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) sv.remove_suffix(1);
          if (!sv.empty()) {
            first_ln.assign(sv.data(), sv.size());
            break;
          }
          pos = (eol < cleaned_reasoning.size()) ? (eol + 1) : cleaned_reasoning.size();
        }
        for (size_t bp = first_ln.find("**"); bp != std::string::npos; bp = first_ln.find("**", bp)) {
          first_ln.erase(bp, 2);
        }
      }
      item.tool_summary = utf::utf8ToWide(utf::truncateUtf8Safe(first_ln, 140, "…"));
      item.body = utf::utf8ToWide(cleaned_reasoning);
      item.interrupted = is_interrupted;
      item.collapsed = true;
      raw_items_.push_back(std::move(item));
    } else if (blk.type == llm::ContentBlock::Type::ToolCall) {
      msg_has_non_text_block = true;
      turns_[turn_num].has_post_prose_block = true;
      ensureToolCallItem(ev.seq, turn_num, step_num,
                         blk.tool_call_id, blk.tool_name, blk.tool_arguments);
    } else if (blk.type == llm::ContentBlock::Type::Text) {
      const bool has_non_ws = std::any_of(blk.text.begin(), blk.text.end(), [](unsigned char ch) {
        return ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n';
      });
      if (!has_non_ws) continue;
      if (!is_interrupted) {
        msg_has_non_ws_text = true;
        turns_[turn_num].has_asst_reply = true;
        turns_[turn_num].has_post_prose_block = false;
      }
      const std::string prev = collapsePreviewUtf8(blk.text, 120);
      if (!prev.empty()) turns_[turn_num].response_preview = prev;

      ChatDisplayItem item;
      item.stable_id = (ev.seq << 16) | (event_local_id_++);
      item.seq = ev.seq;
      item.turn = turn_num;
      item.step = step_num;
      item.kind = ChatDisplayItem::Kind::Assistant;
      item.assistant_msg_id = msg.id;
      item.title = L"DeepSeek";
      item.body = utf::utf8ToWide(blk.text);
      item.interrupted = is_interrupted;
      item.collapsed = false;
      raw_items_.push_back(std::move(item));
    }
  }
  // 本条定稿助手消息仅含思考/工具而不含非空正文时，不得沿用此前旧正文作为轮末可分支依据
  if (msg_has_non_text_block && !msg_has_non_ws_text) {
    turns_[turn_num].has_post_prose_block = true;
  }
}

void SessionViewProjector::handleTurnEndEvent(const compat::SessionEvent& ev) {
  const bool en = opts_.english;
  in_turn_ = false;
  const int t = (ev.data.is_object() && ev.data.contains("turn") && ev.data["turn"].is_number_integer())
                    ? ev.data["turn"].get<int>()
                    : cur_turn_;
  turns_[t].end_ms = std::max(turns_[t].end_ms, ev.time_ms);
  turns_[t].last_seq = std::max(turns_[t].last_seq, ev.seq);
  turns_[t].turn_end_seq = ev.seq;
  auto& tf = turn_facts_[t];
  tf.turn = t;
  tf.closed = true;
  tf.end_ms = std::max(tf.end_ms, ev.time_ms);

  std::string turn_end_kind;
  std::string turn_end_err_code;
  if (ev.data.is_object() && ev.data.contains("reason") && ev.data["reason"].is_object()) {
    const auto& rsn = ev.data["reason"];
    const std::string rkind = safeJsonStr(rsn, "kind");
    turn_end_kind = rkind;
    if (rkind == "error") {
      tf.failed = true;
      turns_[t].has_post_prose_block = true;
      flushPendingAttemptAsInterrupted(t, ev.seq);
      ChatDisplayItem err;
      err.stable_id = (ev.seq << 16) | (event_local_id_++);
      err.seq = ev.seq;
      err.turn = t;
      err.kind = ChatDisplayItem::Kind::TurnError;
      err.is_error = true;
      err.collapsed = false;
      std::string raw_code;
      std::string raw_msg = "Turn failed";
      if (rsn.contains("error") && rsn["error"].is_object()) {
        raw_code = safeJsonStr(rsn["error"], "code");
        raw_msg = safeJsonStr(rsn["error"], "message", "Turn failed");
      }
      turn_end_err_code = raw_code;
      err.error_code = utf::utf8ToWide(raw_code);
      err.body = formatFailureMessage(raw_code, raw_msg, en);
      const bool is_stopped = (raw_code == "ACCOUNT_SIGNED_OUT" || raw_code == "INTERRUPTED");
      err.title = is_stopped ? (en ? L"Task stopped" : L"任务已停止")
                             : (en ? L"Turn failed" : L"本轮运行失败");
      raw_items_.push_back(std::move(err));
    } else if (rkind == "aborted") {
      tf.aborted = true;
      turns_[t].has_post_prose_block = true;
      flushPendingAttemptAsInterrupted(t, ev.seq);
      if (rsn.contains("reason") && rsn["reason"].is_object() &&
          safeJsonStr(rsn["reason"], "reason") == "deepseek-account/signed-out") {
        ChatDisplayItem err;
        err.stable_id = (ev.seq << 16) | (event_local_id_++);
        err.seq = ev.seq;
        err.turn = t;
        err.kind = ChatDisplayItem::Kind::TurnError;
        err.is_error = true;
        err.collapsed = false;
        err.error_code = L"ACCOUNT_SIGNED_OUT";
        err.title = en ? L"Task stopped" : L"任务已停止";
        err.body = formatFailureMessage("ACCOUNT_SIGNED_OUT", {}, en);
        raw_items_.push_back(std::move(err));
      }
    } else if (rkind == "interrupted") {
      // 对齐原版 TurnProcessNodeView.tsx / MessageItem.tsx：interrupted 与 aborted 同归为「任务已停止 / Task stopped」
      tf.aborted = true;
      turns_[t].has_post_prose_block = true;
      flushPendingAttemptAsInterrupted(t, ev.seq);
      ChatDisplayItem err;
      err.stable_id = (ev.seq << 16) | (event_local_id_++);
      err.seq = ev.seq;
      err.turn = t;
      err.kind = ChatDisplayItem::Kind::TurnError;
      err.is_error = true;
      err.collapsed = false;
      err.error_code = L"INTERRUPTED";
      err.title = en ? L"Task stopped" : L"任务已停止";
      err.body = formatFailureMessage("INTERRUPTED", {}, en);
      raw_items_.push_back(std::move(err));
    } else if (rkind == "max-tokens") {
      // max-tokens 仅在视觉上抑制操作栏常显，允许用户从该轮正文分支（对齐原版 TurnTailNodeView skipWarning）
      turns_[t].hit_max_tokens = true;
    }
  }
  continuation_.onTurnEnd(ev.seq, turn_end_kind, turn_end_err_code);

  // 结算本轮尚未收到结果的悬挂工具调用及名下 PTC 子调用与未决重试状态
  if (tf.aborted || tf.failed) {
    for (auto& item : raw_items_) {
      if (item.turn != t) continue;
      if (item.kind == ChatDisplayItem::Kind::ToolCall && !item.tool_done) {
        item.tool_done = true;
        item.interrupted = true;
        if (item.duration_ms < 0) item.duration_ms = 0;
        ptc_agg_.settleParent(item.call_id);
      } else if (item.kind == ChatDisplayItem::Kind::ModelRetry) {
        if (item.retry_state == ChatDisplayItem::RetryState::Scheduled) {
          item.retry_state = ChatDisplayItem::RetryState::Cancelled;
        } else if (item.retry_state == ChatDisplayItem::RetryState::Started) {
          item.retry_state = tf.failed ? ChatDisplayItem::RetryState::Failed
                                       : ChatDisplayItem::RetryState::Cancelled;
        }
      }
    }
  }

  if (turns_[t].hit_max_tokens) {
    ChatDisplayItem mt;
    mt.stable_id = (ev.seq << 16) | (event_local_id_++);
    mt.seq = ev.seq;
    mt.turn = t;
    mt.kind = ChatDisplayItem::Kind::TurnMaxTokens;
    mt.collapsed = false;
    mt.title = en ? L"Output limit reached" : L"达到单次输出长度上限";
    mt.body = en ? L"Generation paused at max_tokens; send \"continue\" to resume."
                 : L"回答已触达模型单次最大输出 Token 上限，可输入「继续」衔接生成。";
    raw_items_.push_back(std::move(mt));
  }

  emitTurnTailIfNeeded(t, ev.seq);
}

}  // namespace dsh::ui
