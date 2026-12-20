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

void SessionViewProjector::handleToolCallEvent(const compat::SessionEvent& ev) {
  std::string cid = safeJsonStr(ev.data, "callId");
  if (cid.empty()) cid = safeJsonStr(ev.data, "toolCallId");
  const std::string tname = safeJsonStr(ev.data, "name");
  std::string targs;
  if (ev.data.contains("arguments")) {
    targs = ev.data["arguments"].is_string()
                ? ev.data["arguments"].get<std::string>()
                : ev.data["arguments"].dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  }
  const int t = static_cast<int>(safeJsonInt(ev.data, "turn", cur_turn_));
  const int s = static_cast<int>(safeJsonInt(ev.data, "step", cur_step_));
  turns_[t].has_post_prose_block = true;
  ensureToolCallItem(ev.seq, t, s, cid, tname, targs);
  if (!cid.empty() && call_to_item_idx_.contains(cid)) {
    raw_items_[call_to_item_idx_[cid]].duration_ms = -ev.time_ms;  // 暂存负起始时间戳计算工具耗时
  }
}

void SessionViewProjector::handleToolResultEvent(const compat::SessionEvent& ev) {
  const nlohmann::json* meta_ptr = (ev.data.contains("meta") && ev.data["meta"].is_object())
                                       ? &ev.data["meta"]
                                       : nullptr;
  llm::Message tool_msg;
  if (ev.data.contains("message") && ev.data["message"].is_object()) {
    tool_msg = llm::messageFromJson(ev.data["message"]);
  }
  const std::string& cid = tool_msg.tool_call_id;
  // 追加至上下文表面的工具结果位于助手文本之后时，阻止该轮以旧正文名义触发分支
  if (std::holds_alternative<bool>(ev.surface_op) && std::get<bool>(ev.surface_op)) {
    int result_turn = (ev.data.contains("turn") && ev.data["turn"].is_number_integer())
                          ? ev.data["turn"].get<int>()
                          : -1;
    if (result_turn <= 0 && !cid.empty()) {
      if (auto it = call_to_item_idx_.find(cid); it != call_to_item_idx_.end() && it->second < raw_items_.size()) {
        result_turn = raw_items_[it->second].turn;
      }
    }
    if (result_turn <= 0) result_turn = cur_turn_;
    turns_[result_turn].has_post_prose_block = true;
  }
  if (!cid.empty() && meta_ptr) {
    // 同步绑定子代理工具结果到 subagent/catalog 记录，更新卡片跳转 ID 与同步完成态
    const std::string child_sid = safeJsonStr(*meta_ptr, "childSessionId");
    if (!child_sid.empty()) {
      if (auto sit = subagent_idx_by_id_.find(child_sid);
          sit != subagent_idx_by_id_.end() && sit->second < spawned_subagents_.size()) {
        auto& srec = spawned_subagents_[sit->second];
        srec.call_id = cid;
        subagent_idx_by_call_[cid] = sit->second;
        if (auto cit = call_to_item_idx_.find(cid); cit != call_to_item_idx_.end() && cit->second < raw_items_.size()) {
          raw_items_[cit->second].subagent_session_id = child_sid;
        }
        if (!safeJsonBool(*meta_ptr, "background", false)) {
          srec.running = false;
          srec.failed = tool_msg.is_error;
        }
      }
    }
    {
      nlohmann::json merged = *meta_ptr;
      // 若 tool-workflow/* 已在执行期间投影出含成员明细的结构化 phases，保留其结构不被结果里的纯字符串数组覆盖
      auto prev_it = call_metas_.find(cid);
      if (prev_it != call_metas_.end() && prev_it->second.is_object() &&
          prev_it->second.contains("phases") && prev_it->second["phases"].is_array() &&
          !prev_it->second["phases"].empty() && prev_it->second["phases"].front().is_object()) {
        const bool incoming_has_obj_phases =
            merged.contains("phases") && merged["phases"].is_array() &&
            !merged["phases"].empty() && merged["phases"].front().is_object();
        if (!incoming_has_obj_phases) {
          merged["phases"] = prev_it->second["phases"];
        }
      }
      call_metas_[cid] = std::move(merged);
    }
    if (meta_ptr->contains("diffs") && (*meta_ptr)["diffs"].is_array()) {
      auto& dvec = call_diffs_[cid];
      for (const auto& dj : (*meta_ptr)["diffs"]) {
        if (!dj.is_object()) continue;
        ToolDiffRecord rec;
        rec.file_path = safeJsonStr(dj, "path");
        if (rec.file_path.empty()) rec.file_path = safeJsonStr(dj, "filePath");
        rec.old_text = utf::capUtf8Prefix(safeJsonStr(dj, "oldText"), 65536);
        rec.new_text = utf::capUtf8Prefix(safeJsonStr(dj, "newText"), 65536);
        dvec.push_back(std::move(rec));
      }
    }
  }

  std::string joined_out;
  std::string img_hash;
  std::vector<ToolImageRef> image_refs;
  bool image_all_rendered = true;
  bool image_has_envelope = false;
  std::string image_extra;
  auto is_image_envelope = [](std::string_view text) {
    return text.starts_with("<path>") && text.find("</path>\n<type>image</type>\n<content>\n") != std::string_view::npos &&
           text.ends_with("\n</content>");
  };
  for (const auto& blk : tool_msg.content) {
    if (blk.type == llm::ContentBlock::Type::Text) {
      if (!blk.text_valid) image_all_rendered = false;
      if (!blk.text.empty()) {
        if (!joined_out.empty()) joined_out.push_back('\n');
        joined_out.append(blk.text);
        if (is_image_envelope(blk.text)) image_has_envelope = true;
        else {
          if (!image_extra.empty()) image_extra.push_back('\n');
          image_extra.append(blk.text);
        }
      }
    } else if (blk.type == llm::ContentBlock::Type::Image) {
      ToolImageRef ref;
      if (!blk.image_hash.empty()) {
        img_hash = blk.image_hash;
        ref.attachment_id = compat::canonicalAttachmentId(blk.image_hash);
      }
      ref.media_type = blk.image_media_type;
      ref.bytes = blk.file_bytes;
      ref.width = blk.image_width;
      ref.height = blk.image_height;
      ref.original_width = blk.image_original_width;
      ref.original_height = blk.image_original_height;
      image_refs.push_back(std::move(ref));
    } else {
      image_all_rendered = false;
    }
  }

  if (!cid.empty()) {
    auto it = call_to_item_idx_.find(cid);
    if (it != call_to_item_idx_.end() && it->second < raw_items_.size()) {
      auto& target = raw_items_[it->second];
      if (target.duration_ms < 0 && ev.time_ms > 0) {
        const int64_t call_t0 = -target.duration_ms;
        target.duration_ms = std::max<int64_t>(0, ev.time_ms - call_t0);
        stats_.tool_ms += target.duration_ms;
      } else {
        target.duration_ms = 0;
      }
      if (!img_hash.empty()) target.image_attachment_id = img_hash;
      if (!image_refs.empty()) {
        const std::string meta_path = (meta_ptr && meta_ptr->contains("path") && (*meta_ptr)["path"].is_string())
                                          ? (*meta_ptr)["path"].get<std::string>()
                                          : std::string{};
        const std::wstring extra_w = image_extra.empty() ? std::wstring{} : utf::utf8ToWide(image_extra);
        for (auto& ref : image_refs) {
          ref.path = meta_path;
          ref.extra_text = extra_w;
        }
        target.tool_images = image_refs;
        target.image_card_valid = image_all_rendered && image_has_envelope && !meta_path.empty();
      }
      ToolCardProjector::attachToolResult(joined_out, tool_msg.is_error || ev.data.contains("error"),
                                          meta_ptr, opts_.workspace_utf8, target);
      if (target.tool_name == L"run_code" || target.tool_name == L"cua_run_code") {
        ptc_agg_.settleParent(cid);
      }
      if (target.tool_has_plan_review) {
        target.collapsed = false;
      }
      // 对齐原版 ScheduleTurnCard：记录本轮成功创建的定时任务供 TurnTail 独立展示
      if (!target.is_error && target.tool_name == L"schedule_create") {
        nlohmann::json sched = nlohmann::json::object();
        try {
          if (!target.tool_args_utf8.empty()) sched = nlohmann::json::parse(target.tool_args_utf8);
        } catch (...) {
        }
        if (meta_ptr && meta_ptr->is_object()) {
          for (const auto& [k, v] : meta_ptr->items()) sched[k] = v;
        } else if (!joined_out.empty() && joined_out.front() == '{') {
          try {
            const auto parsed = nlohmann::json::parse(joined_out);
            if (parsed.is_object()) {
              for (const auto& [k, v] : parsed.items()) sched[k] = v;
            }
          } catch (...) {
          }
        }
        if (sched.is_object() && !sched.empty()) {
          turns_[target.turn].created_schedules.push_back(std::move(sched));
        }
      }

      // 若 tool/result 携带了精确前后文本 Diff，逐文件同步刷新工具卡与本轮变更汇总（兼容多文件 apply_patch）
      if (call_diffs_.contains(cid) && !call_diffs_[cid].empty()) {
        const auto& diffs = call_diffs_[cid];
        target.diff_before_utf8 = diffs[0].old_text;
        target.diff_after_utf8 = diffs[0].new_text;
        int total_added = 0;
        int total_removed = 0;
        for (const auto& d : diffs) {
          int a_cnt = 0;
          int r_cnt = 0;
          computeLineDiffCounts(d.old_text, d.new_text, a_cnt, r_cnt);
          total_added += a_cnt;
          total_removed += r_cnt;

          std::wstring rel_path = !d.file_path.empty()
                                      ? utf::utf8ToWide(stripWorkspacePrefixUtf8(d.file_path, opts_.workspace_utf8))
                                      : target.tool_file_path;
          if (rel_path.empty()) continue;
          for (auto& pf : target.patch_files) {
            if (pf.path == rel_path) {
              pf.added = a_cnt;
              pf.removed = r_cnt;
              break;
            }
          }
          auto& cf = turns_[target.turn].changed_files[rel_path];
          cf.rel_path = rel_path;
          cf.language = guessEditorLanguage(rel_path);
          // 同一文件单轮多次编辑时保留首次编辑前的基线（含新建空文件基线），按净变更重算行增删统计
          if (!cf.has_diff_baseline) {
            cf.diff_before_utf8 = d.old_text;
            cf.has_diff_baseline = true;
          }
          cf.diff_after_utf8 = d.new_text;
          computeLineDiffCounts(cf.diff_before_utf8, cf.diff_after_utf8, cf.added, cf.removed);
        }
        target.diff_added = total_added;
        target.diff_removed = total_removed;
        // 已归并到目标工具卡与轮次变更汇总后立即释放暂存 Diff/Meta，避免数千次编辑累积常驻
        call_diffs_.erase(cid);
      }
      call_metas_.erase(cid);
    }
  }
}

void SessionViewProjector::handleWorkflowEvent(const compat::SessionEvent& ev) {
  const std::string run_id = safeJsonStr(ev.data, "runId");
  std::string call_id = safeJsonStr(ev.data, "callId");
  if (!run_id.empty() && !call_id.empty()) {
    wf_run_to_call_[run_id] = call_id;
  } else if (call_id.empty() && !run_id.empty()) {
    if (auto it = wf_run_to_call_.find(run_id); it != wf_run_to_call_.end()) {
      call_id = it->second;
    }
  }
  if (call_id.empty()) {
    // 兜底匹配当前最近一条尚未完结的 workflow 工具调用
    for (auto it = raw_items_.rbegin(); it != raw_items_.rend(); ++it) {
      if (it->kind == ChatDisplayItem::Kind::ToolCall && !it->tool_done &&
          (it->tool_name == L"workflow" || it->tool_name == L"run_workflow")) {
        call_id = it->call_id;
        if (!run_id.empty()) wf_run_to_call_[run_id] = call_id;
        break;
      }
    }
  }
  if (call_id.empty()) return;

  auto& meta = call_metas_[call_id];
  if (!meta.is_object()) meta = nlohmann::json::object();
  meta["cardType"] = "workflow";
  if (!run_id.empty()) meta["runId"] = run_id;
  if (!meta.contains("phases") || !meta["phases"].is_array()) {
    meta["phases"] = nlohmann::json::array();
  }

  auto& phases = meta["phases"];
  auto ensurePhase = [&]() -> nlohmann::json& {
    if (phases.empty()) {
      phases.push_back({{"title", opts_.english ? "Execution" : "执行阶段"},
                        {"status", "running"},
                        {"members", nlohmann::json::array()}});
    }
    return phases.back();
  };

  if (ev.type == "tool-workflow/run-start") {
    std::string desc = safeJsonStr(ev.data, "name");
    if (desc.empty()) desc = safeJsonStr(ev.data, "description");
    if (!desc.empty()) meta["description"] = desc;
  } else if (ev.type == "tool-workflow/phase") {
    if (!phases.empty() && phases.back().is_object() &&
        safeJsonStr(phases.back(), "status") == "running") {
      phases.back()["status"] = "completed";
    }
    const std::string title = safeJsonStr(ev.data, "title");
    if (!title.empty()) {
      phases.push_back({{"title", title}, {"status", "running"}, {"members", nlohmann::json::array()}});
    }
  } else if (ev.type == "tool-workflow/agent-start") {
    auto& ph = ensurePhase();
    if (!ph.contains("members") || !ph["members"].is_array()) ph["members"] = nlohmann::json::array();
    std::string aid = safeJsonStr(ev.data, "agentId");
    if (aid.empty() && ev.data.contains("seq") && ev.data["seq"].is_number_integer()) {
      aid = "ag_" + std::to_string(ev.data["seq"].get<int>());
    }
    std::string lbl = safeJsonStr(ev.data, "label");
    if (lbl.empty()) lbl = safeJsonStr(ev.data, "name");
    if (lbl.empty()) lbl = safeJsonStr(ev.data, "role", "worker");
    std::string child_sid = safeJsonStr(ev.data, "childId");
    if (child_sid.empty()) child_sid = safeJsonStr(ev.data, "childSessionId");
    ph["members"].push_back({{"agentId", aid}, {"label", lbl}, {"status", "running"}, {"childSessionId", child_sid}});
  } else if (ev.type == "tool-workflow/agent-end") {
    std::string aid = safeJsonStr(ev.data, "agentId");
    if (aid.empty() && ev.data.contains("seq") && ev.data["seq"].is_number_integer()) {
      aid = "ag_" + std::to_string(ev.data["seq"].get<int>());
    }
    std::string child_sid = safeJsonStr(ev.data, "childId");
    if (child_sid.empty()) child_sid = safeJsonStr(ev.data, "childSessionId");
    const std::string outcome = safeJsonStr(ev.data, "outcome");
    const bool ok = outcome.empty() ? safeJsonBool(ev.data, "ok", true) : (outcome == "completed");
    const std::string st = ok ? "completed" : "failed";
    bool updated = false;
    for (auto pit = phases.rbegin(); pit != phases.rend() && !updated; ++pit) {
      if (!pit->is_object() || !pit->contains("members") || !(*pit)["members"].is_array()) continue;
      for (auto& m : (*pit)["members"]) {
        if (m.is_object() && !aid.empty() && safeJsonStr(m, "agentId") == aid) {
          m["status"] = st;
          if (!child_sid.empty()) m["childSessionId"] = child_sid;
          updated = true;
          break;
        }
      }
    }
    if (!updated && !aid.empty()) {
      auto& ph = ensurePhase();
      std::string lbl = safeJsonStr(ev.data, "label");
      if (lbl.empty()) lbl = safeJsonStr(ev.data, "role", aid);
      ph["members"].push_back({{"agentId", aid},
                               {"label", lbl},
                               {"status", st},
                               {"childSessionId", child_sid}});
    }
  } else if (ev.type == "tool-workflow/run-end") {
    const std::string stop_reason = safeJsonStr(ev.data, "stopReason");
    const bool ok = stop_reason.empty() ? safeJsonBool(ev.data, "ok", true) : (stop_reason == "completed");
    if (ev.data.contains("durationMs") && ev.data["durationMs"].is_number_integer()) {
      meta["durationMs"] = ev.data["durationMs"];
    }
    if (ev.data.contains("agentCalls") && ev.data["agentCalls"].is_number_integer()) {
      meta["agentCalls"] = ev.data["agentCalls"];
    }
    for (auto& ph : phases) {
      if (ph.is_object() && safeJsonStr(ph, "status") == "running") {
        ph["status"] = ok ? "completed" : "failed";
      }
    }
  }

  if (auto idx_it = call_to_item_idx_.find(call_id); idx_it != call_to_item_idx_.end() &&
      idx_it->second < raw_items_.size()) {
    raw_items_[idx_it->second].setToolMeta(meta);
    ++raw_items_[idx_it->second].revision;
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
