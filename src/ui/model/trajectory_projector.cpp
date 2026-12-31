#include "ui/model/trajectory_projector.h"

#include "base/log.h"
#include "base/utf.h"
#include "compat/session_store.h"
#include "llm/types.h"
#include "ui/model/session_projector.h"

#include <algorithm>
#include <cmath>

namespace dsh::ui {

namespace {

std::string joinTextParts(const nlohmann::json& content, size_t cap) {
  std::string out;
  auto push = [&](std::string_view sv) {
    if (sv.empty() || out.size() >= cap) return;
    if (!out.empty()) out.push_back('\n');
    out.append(utf::capUtf8Prefix(sv, cap - out.size()));
  };
  if (content.is_string()) {
    push(content.get_ref<const std::string&>());
  } else if (content.is_array()) {
    for (const auto& blk : content) {
      if (out.size() >= cap) break;
      if (blk.is_string()) {
        push(blk.get_ref<const std::string&>());
      } else if (blk.is_object()) {
        const std::string t = safeJsonStr(blk, "type", "text");
        if ((t == "text" || t == "reasoning" || t == "thinking") &&
            blk.contains("text") && blk["text"].is_string()) {
          push(blk["text"].get_ref<const std::string&>());
        }
      }
    }
  }
  return out;
}

std::string safeDumpPretty(const nlohmann::json& j, size_t cap = 32768) {
  try {
    return utf::capUtf8Prefix(j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace), cap);
  } catch (...) {
    return "{}";
  }
}

const nlohmann::json* findUsageObj(const nlohmann::json& data) {
  if (!data.is_object()) return nullptr;
  if (data.contains("usage") && data["usage"].is_object()) return &data["usage"];
  if (data.contains("stream") && data["stream"].is_array()) {
    for (auto it = data["stream"].rbegin(); it != data["stream"].rend(); ++it) {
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

}  // namespace

TrajectoryProjector::TrajectoryProjector(std::string workspace_utf8, bool english, TrFn tr)
    : workspace_utf8_(std::move(workspace_utf8)), english_(english), tr_(std::move(tr)) {}

void TrajectoryProjector::ensureTurnRow(int turn, uint64_t seq, int64_t time_ms) {
  if (turn <= 0) turn = 1;
  auto it = turns_.find(turn);
  if (it != turns_.end()) {
    if (time_ms > 0) {
      if (it->second.start_ms <= 0) it->second.start_ms = time_ms;
      it->second.end_ms = std::max(it->second.end_ms, time_ms);
    }
    return;
  }

  TurnTrack tt;
  tt.row_idx = rows_.size();
  tt.key = (static_cast<uint64_t>(turn) << 32) | 0x1000ULL;
  tt.start_ms = time_ms;
  tt.end_ms = time_ms;

  TrajectoryRow r;
  r.seq = seq;
  r.group_key = tt.key;
  r.level = TrajectoryRow::Level::TurnGroup;
  r.cell_kind = TrajectoryCellKind::Event;
  r.turn = turn;
  r.step = 0;
  r.lane = 0;
  r.timestamp_ms = time_ms;
  r.role_tag = trTextSub(tr_, english_, L"第 {turn} 轮", L"Turn {turn}", L"{turn}", std::to_wstring(turn));
  r.type = L"turn";
  r.summary = r.role_tag;
  r.inspector.seq = seq;
  r.inspector.turn = turn;
  r.inspector.timestamp_ms = time_ms;
  r.inspector.event_type = "turn";

  rows_.push_back(std::move(r));
  turns_[turn] = tt;
}

void TrajectoryProjector::ensureStepRow(int turn, int step, uint64_t seq, int64_t time_ms) {
  if (turn <= 0) turn = 1;
  if (step <= 0) step = 1;
  ensureTurnRow(turn, seq, time_ms);
  const std::pair<int, int> skey{turn, step};
  auto it = steps_.find(skey);
  if (it != steps_.end()) {
    if (time_ms > 0) {
      if (it->second.start_ms <= 0) it->second.start_ms = time_ms;
      it->second.end_ms = std::max(it->second.end_ms, time_ms);
    }
    return;
  }

  auto& tt = turns_[turn];
  ++tt.step_count;

  StepTrack st;
  st.row_idx = rows_.size();
  st.key = (static_cast<uint64_t>(turn) << 32) | (0x2000ULL + static_cast<uint64_t>(step));
  st.turn_key = tt.key;
  st.turn = turn;
  st.step = step;
  st.request_num = next_request_num_++;
  st.start_ms = time_ms;
  st.end_ms = time_ms;
  st.provider = active_provider_;
  st.model = active_model_;
  st.options_json = active_options_json_;
  st.sys_prompt = active_sys_prompt_;
  st.prev_sys_prompt = prev_sys_prompt_;
  st.tools_json = active_tools_json_;
  st.prev_tools_json = prev_tools_json_;

  TrajectoryRow r;
  r.seq = seq;
  r.group_key = st.key;
  r.parent_turn_key = tt.key;
  r.level = TrajectoryRow::Level::StepGroup;
  r.cell_kind = TrajectoryCellKind::Event;
  r.turn = turn;
  r.step = step;
  r.request_num = st.request_num;
  r.lane = 1;
  r.timestamp_ms = time_ms;
  r.role_tag = L"#" + std::to_wstring(st.request_num);
  r.type = L"step";
  r.model_badge = utf::utf8ToWide(active_model_);
  r.summary = trTextSub(tr_, english_, L"步骤 {step}", L"Step {step}", L"{step}", std::to_wstring(step)) +
              (active_model_.empty() ? L"" : (L" · " + r.model_badge));
  r.inspector.seq = seq;
  r.inspector.turn = turn;
  r.inspector.step = step;
  r.inspector.request_num = st.request_num;
  r.inspector.timestamp_ms = time_ms;
  r.inspector.event_type = "step";
  r.inspector.provider = active_provider_;
  r.inspector.model = active_model_;
  r.inspector.options_json = active_options_json_;
  r.inspector.system_prompt = active_sys_prompt_;
  r.inspector.prev_system_prompt = prev_sys_prompt_;
  r.inspector.tools_json = active_tools_json_;
  r.inspector.prev_tools_json = prev_tools_json_;

  rows_.push_back(std::move(r));
  steps_[skey] = std::move(st);
}

void TrajectoryProjector::feed(const compat::SessionEvent& ev, int cur_turn, int cur_step) {
  // 统一归一化轮次与步骤编号（最小为 1），避免 0 索引隐式构造默认轨道并覆盖 rows_[0]
  cur_turn = std::max(1, cur_turn);
  cur_step = std::max(1, cur_step);
  if (ev.time_ms > 0) {
    min_time_ms_ = std::min(min_time_ms_, ev.time_ms);
    max_time_ms_ = std::max(max_time_ms_, ev.time_ms);
  }
  if (std::holds_alternative<compat::SurfaceReplace>(ev.surface_op)) {
    const auto rep = std::get<compat::SurfaceReplace>(ev.surface_op);
    markShadowedRange(rep.start_seq, rep.end_seq);
  }

  if (ev.type == "turn/start") {
    ensureTurnRow(cur_turn, ev.seq, ev.time_ms);
    return;
  }
  if (ev.type == "turn/end") {
    auto it = turns_.find(cur_turn);
    if (it != turns_.end() && ev.time_ms > 0 && it->second.start_ms > 0) {
      it->second.end_ms = std::max(it->second.end_ms, ev.time_ms);
      rows_[it->second.row_idx].duration_ms = std::max<int64_t>(0, it->second.end_ms - it->second.start_ms);
      rows_[it->second.row_idx].inspector.duration_ms = rows_[it->second.row_idx].duration_ms;
    }
    return;
  }
  if (ev.type == "step/start") {
    ensureStepRow(cur_turn, cur_step, ev.seq, ev.time_ms);
    return;
  }
  if (ev.type == "model/selection" && ev.data.is_object()) {
    active_provider_ = safeJsonStr(ev.data, "provider", active_provider_);
    active_model_ = safeJsonStr(ev.data, "model", active_model_);
    const std::string oj = safeDumpPretty(ev.data, 8192);
    if (!active_options_json_ || *active_options_json_ != oj) {
      active_options_json_ = std::make_shared<const std::string>(oj);
    }
    return;
  }
  if (ev.type == "request/header" && ev.data.is_object() &&
      ev.data.contains("header") && ev.data["header"].is_object()) {
    const auto& hdr = ev.data["header"];
    const nlohmann::json* cfg_obj =
        (hdr.contains("config") && hdr["config"].is_object()) ? &hdr["config"] : &hdr;
    if (cfg_obj->contains("provider") && (*cfg_obj)["provider"].is_string()) {
      active_provider_ = (*cfg_obj)["provider"].get<std::string>();
    }
    if (cfg_obj->contains("model") && (*cfg_obj)["model"].is_string()) {
      active_model_ = (*cfg_obj)["model"].get<std::string>();
    }
    if (hdr.contains("system") && hdr["system"].is_string()) {
      const std::string sp = hdr["system"].get<std::string>();
      if (!active_sys_prompt_ || *active_sys_prompt_ != sp) {
        prev_sys_prompt_ = active_sys_prompt_;
        active_sys_prompt_ = std::make_shared<const std::string>(sp);
      }
    }
    if (hdr.contains("tools") && hdr["tools"].is_array()) {
      const std::string tj = safeDumpPretty(hdr["tools"], 65536);
      if (!active_tools_json_ || *active_tools_json_ != tj) {
        prev_tools_json_ = active_tools_json_;
        active_tools_json_ = std::make_shared<const std::string>(tj);
      }
    }
    nlohmann::json opt_j = nlohmann::json::object();
    for (const char* k : {"provider", "model", "maxTokens", "temperature", "reasoningEffort", "thinking"}) {
      if (cfg_obj->contains(k)) opt_j[k] = (*cfg_obj)[k];
      else if (hdr.contains(k)) opt_j[k] = hdr[k];
    }
    if (hdr.contains("adapterDefaults") && hdr["adapterDefaults"].is_object()) {
      opt_j["adapterDefaults"] = hdr["adapterDefaults"];
    }
    const std::string oj = safeDumpPretty(opt_j, 8192);
    if (!active_options_json_ || *active_options_json_ != oj) {
      active_options_json_ = std::make_shared<const std::string>(oj);
    }

    auto sit = steps_.find({cur_turn, cur_step});
    if (sit != steps_.end()) {
      sit->second.provider = active_provider_;
      sit->second.model = active_model_;
      sit->second.options_json = active_options_json_;
      sit->second.sys_prompt = active_sys_prompt_;
      sit->second.prev_sys_prompt = prev_sys_prompt_;
      sit->second.tools_json = active_tools_json_;
      sit->second.prev_tools_json = prev_tools_json_;
      auto& sr = rows_[sit->second.row_idx];
      sr.model_badge = utf::utf8ToWide(active_model_);
      sr.summary = trTextSub(tr_, english_, L"步骤 {step}", L"Step {step}", L"{step}", std::to_wstring(cur_step)) +
                   (active_model_.empty() ? L"" : (L" · " + sr.model_badge));
      sr.inspector.provider = active_provider_;
      sr.inspector.model = active_model_;
      sr.inspector.options_json = active_options_json_;
      sr.inspector.system_prompt = active_sys_prompt_;
      sr.inspector.prev_system_prompt = prev_sys_prompt_;
      sr.inspector.tools_json = active_tools_json_;
      sr.inspector.prev_tools_json = prev_tools_json_;
    }
    return;
  }
  if (ev.type == "compaction/summary" && ev.data.is_object() &&
      ev.data.contains("shadowedSeqs") && ev.data["shadowedSeqs"].is_array()) {
    std::vector<uint64_t> seqs;
    for (const auto& s : ev.data["shadowedSeqs"]) {
      if (s.is_number_unsigned() || s.is_number_integer()) seqs.push_back(s.get<uint64_t>());
    }
    markShadowedSeqs(seqs);
  }

  if (ev.type == "system/message" || ev.type == "developer/message") {
    ensureTurnRow(cur_turn, ev.seq, ev.time_ms);
    // 仅提取首行摘要，正文与原始 JSON 在点选检查器时按 seq 按需懒加载
    std::string txt;
    if (ev.data.is_object() && ev.data.contains("content")) txt = joinTextParts(ev.data["content"], 65536);
    else if (ev.data.is_object() && ev.data.contains("message") && ev.data["message"].is_object() &&
             ev.data["message"].contains("content")) {
      txt = joinTextParts(ev.data["message"]["content"], 65536);
    }
    if (ev.type == "system/message" && !txt.empty()) {
      prev_sys_prompt_ = active_sys_prompt_;
      active_sys_prompt_ = std::make_shared<const std::string>(txt);
    }
    TrajectoryRow r;
    r.seq = ev.seq;
    r.parent_turn_key = turns_[cur_turn].key;
    r.level = TrajectoryRow::Level::Cell;
    r.cell_kind = TrajectoryCellKind::System;
    r.turn = cur_turn;
    r.step = cur_step;
    r.lane = 0;
    r.timestamp_ms = ev.time_ms;
    r.role_tag = trText(tr_, english_, L"系统", L"System");
    r.type = utf::utf8ToWide(ev.type);
    r.summary = utf::utf8ToWide(collapsePreviewUtf8(txt, 92));
    if (r.summary.empty()) r.summary = trText(tr_, english_, L"系统提示词", L"System prompt");
    r.inspector.seq = ev.seq;
    r.inspector.turn = cur_turn;
    r.inspector.step = cur_step;
    r.inspector.timestamp_ms = ev.time_ms;
    r.inspector.event_type = ev.type;
    r.inspector.has_rendered = !txt.empty();
    r.inspector.has_input = !txt.empty();
    r.inspector.system_prompt = active_sys_prompt_;
    r.inspector.prev_system_prompt = prev_sys_prompt_;
    seq_to_row_indices_[ev.seq].push_back(rows_.size());
    rows_.push_back(std::move(r));
    return;
  }

  if (ev.type == "user/message") {
    ensureStepRow(cur_turn, cur_step, ev.seq, ev.time_ms);
    const auto& st = steps_[{cur_turn, cur_step}];
    std::string src_kind = "user";
    if (ev.data.is_object() && ev.data.contains("source") && ev.data["source"].is_object()) {
      src_kind = safeJsonStr(ev.data["source"], "kind", "user");
    } else if (ev.data.is_object() && ev.data.contains("message") && ev.data["message"].is_object() &&
               ev.data["message"].contains("source") && ev.data["message"]["source"].is_object()) {
      src_kind = safeJsonStr(ev.data["message"]["source"], "kind", "user");
    }
    std::string txt;
    if (ev.data.is_object() && ev.data.contains("content")) txt = joinTextParts(ev.data["content"], 512);
    else if (ev.data.is_object() && ev.data.contains("message") && ev.data["message"].is_object() &&
             ev.data["message"].contains("content")) {
      txt = joinTextParts(ev.data["message"]["content"], 512);
    }

    const bool is_compact_ckpt = (src_kind == "compact-checkpoint");
    const bool is_ctx = !is_compact_ckpt && (src_kind != "user");

    TrajectoryRow r;
    r.seq = ev.seq;
    r.parent_turn_key = st.turn_key;
    r.parent_step_key = st.key;
    r.level = TrajectoryRow::Level::Cell;
    r.cell_kind = is_compact_ckpt ? TrajectoryCellKind::Compacted
                                  : (is_ctx ? TrajectoryCellKind::Context : TrajectoryCellKind::User);
    r.turn = cur_turn;
    r.step = cur_step;
    r.request_num = st.request_num;
    r.lane = 0;
    r.timestamp_ms = ev.time_ms;
    if (is_compact_ckpt) r.role_tag = trText(tr_, english_, L"压缩摘要", L"Compacted");
    else if (is_ctx) r.role_tag = trText(tr_, english_, L"上下文", L"Context");
    else r.role_tag = trText(tr_, english_, L"用户", L"User");
    r.type = utf::utf8ToWide(ev.type);
    r.summary = utf::utf8ToWide(collapsePreviewUtf8(txt, 96));
    if (r.summary.empty()) r.summary = utf::utf8ToWide(src_kind);
    r.inspector.seq = ev.seq;
    r.inspector.turn = cur_turn;
    r.inspector.step = cur_step;
    r.inspector.request_num = st.request_num;
    r.inspector.timestamp_ms = ev.time_ms;
    r.inspector.event_type = ev.type;
    r.inspector.has_rendered = !txt.empty();
    r.inspector.has_input = !txt.empty();
    r.inspector.system_prompt = st.sys_prompt;
    r.inspector.tools_json = st.tools_json;
    ++rows_[st.row_idx].child_count;
    seq_to_row_indices_[ev.seq].push_back(rows_.size());
    rows_.push_back(std::move(r));
    return;
  }

  if (ev.type == "assistant/attempt") {
    // 重试步中保留首次流式尝试已产出的首 Token 到达时刻，与会话统计投影保持一致
    if (ev.data.is_object() && ev.data.contains("stream")) {
      const int t = static_cast<int>(safeJsonInt(ev.data, "turn", cur_turn));
      const int s = static_cast<int>(safeJsonInt(ev.data, "step", cur_step));
      auto sit = steps_.find({t, s});
      if (sit != steps_.end() && sit->second.first_token_ms <= 0) {
        const int64_t ft = llm::extractStreamFirstTokenMs(ev.data["stream"]);
        if (ft > 0) sit->second.first_token_ms = ft;
      }
    }
    return;
  }

  if (ev.type == "assistant/message") {
    ensureStepRow(cur_turn, cur_step, ev.seq, ev.time_ms);
    auto& st = steps_[{cur_turn, cur_step}];
    if (ev.time_ms > 0) st.end_ms = std::max(st.end_ms, ev.time_ms);
    const int64_t dur = (st.end_ms > st.start_ms && st.start_ms > 0) ? (st.end_ms - st.start_ms) : 0;

    // 优先读取精简事件保留的 firstTokenMs，缺失时从内嵌流记录提取首 Token 到达时刻以计算 TTFT 与流式解码耗时
    int64_t first_tok_ms = -1;
    if (ev.data.is_object()) {
      if (ev.data.contains("firstTokenMs") && ev.data["firstTokenMs"].is_number_integer()) {
        first_tok_ms = ev.data["firstTokenMs"].get<int64_t>();
      }
      if (first_tok_ms < 0 && ev.data.contains("stream")) {
        first_tok_ms = llm::extractStreamFirstTokenMs(ev.data["stream"]);
      }
    }
    if (first_tok_ms > 0 && st.first_token_ms <= 0) {
      st.first_token_ms = first_tok_ms;
    }
    const int64_t ttft_ms =
        (st.first_token_ms > 0 && st.start_ms > 0 && st.first_token_ms >= st.start_ms)
            ? (st.first_token_ms - st.start_ms)
            : -1;
    const int64_t decode_ms =
        (st.first_token_ms > 0 && st.end_ms >= st.first_token_ms)
            ? (st.end_ms - st.first_token_ms)
            : -1;

    int64_t in_t = 0, out_t = 0, cr_t = 0, cw_t = 0, rs_t = 0;
    if (const auto* u = findUsageObj(ev.data)) {
      in_t = std::max<int64_t>(0, safeJsonInt(*u, "inputTokens", 0));
      out_t = std::max<int64_t>(0, safeJsonInt(*u, "outputTokens", 0));
      cr_t = std::max<int64_t>(0, safeJsonInt(*u, "cacheReadTokens", 0));
      cw_t = std::max<int64_t>(0, safeJsonInt(*u, "cacheWriteTokens", 0));
      rs_t = std::max<int64_t>(0, safeJsonInt(*u, "reasoningTokens", 0));
      latest_context_tokens_ = in_t + cr_t + cw_t;
    }
    const int64_t step_tot = in_t + cr_t + cw_t + out_t;
    turns_[cur_turn].total_tokens += out_t;
    rows_[turns_[cur_turn].row_idx].tokens = std::max(rows_[turns_[cur_turn].row_idx].tokens, step_tot);
    rows_[turns_[cur_turn].row_idx].context_tokens = latest_context_tokens_;

    auto& sr = rows_[st.row_idx];
    sr.duration_ms = dur;
    sr.tokens = step_tot;
    sr.context_tokens = latest_context_tokens_;
    sr.inspector.duration_ms = dur;
    sr.inspector.ttft_ms = ttft_ms;
    sr.inspector.decode_ms = decode_ms;
    sr.inspector.uncached_input_tokens = in_t;
    sr.inspector.cache_read_tokens = cr_t;
    sr.inspector.cache_write_tokens = cw_t;
    sr.inspector.output_tokens = out_t;
    sr.inspector.reasoning_tokens = rs_t;
    sr.inspector.cumulative_context_tokens = latest_context_tokens_;

    std::string body_md;
    if (ev.data.is_object() && ev.data.contains("message") && ev.data["message"].is_object() &&
        ev.data["message"].contains("content")) {
      body_md = joinTextParts(ev.data["message"]["content"], 512);
    } else if (ev.data.is_object() && ev.data.contains("content")) {
      body_md = joinTextParts(ev.data["content"], 512);
    }

    TrajectoryRow r;
    r.seq = ev.seq;
    r.parent_turn_key = st.turn_key;
    r.parent_step_key = st.key;
    r.level = TrajectoryRow::Level::Cell;
    r.cell_kind = TrajectoryCellKind::Assistant;
    r.turn = cur_turn;
    r.step = cur_step;
    r.request_num = st.request_num;
    r.lane = 1;
    // 使用请求开始时间而非结束时间，确保 Actual 模式下模型响应条带位于其发起的工具调用之前
    r.timestamp_ms = (st.start_ms > 0) ? st.start_ms : ev.time_ms;
    r.duration_ms = dur;
    r.tokens = out_t;
    r.context_tokens = latest_context_tokens_;
    r.role_tag = trText(tr_, english_, L"助手", L"Assistant");
    r.type = L"assistant/message";
    r.model_badge = utf::utf8ToWide(st.model);
    r.summary = utf::utf8ToWide(collapsePreviewUtf8(body_md, 96));
    if (r.summary.empty()) r.summary = trText(tr_, english_, L"发起工具调用", L"Tool invocation response");
    r.inspector = sr.inspector;
    r.inspector.seq = ev.seq;
    r.inspector.timestamp_ms = ev.time_ms;
    r.inspector.event_type = ev.type;
    r.inspector.finish_reason = safeJsonStr(ev.data, "finishReason");
    r.inspector.has_rendered = !body_md.empty();
    r.inspector.has_output = !body_md.empty();
    ++sr.child_count;
    seq_to_row_indices_[ev.seq].push_back(rows_.size());
    rows_.push_back(std::move(r));
    return;
  }

  if (ev.type == "tool/call" && ev.data.is_object()) {
    ensureStepRow(cur_turn, cur_step, ev.seq, ev.time_ms);
    auto& st = steps_[{cur_turn, cur_step}];
    std::string cid = safeJsonStr(ev.data, "callId");
    if (cid.empty()) cid = safeJsonStr(ev.data, "toolCallId");
    const std::string tname = safeJsonStr(ev.data, "name");
    std::string targs_preview;
    bool has_args = false;
    if (ev.data.contains("arguments")) {
      if (ev.data["arguments"].is_string()) {
        const auto& s = ev.data["arguments"].get_ref<const std::string&>();
        has_args = !s.empty();
        targs_preview = collapsePreviewUtf8(s, 52);
      } else if (!ev.data["arguments"].is_null()) {
        has_args = true;
        targs_preview = collapsePreviewUtf8(
            ev.data["arguments"].dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), 52);
      }
    }

    TrajectoryRow r;
    r.seq = ev.seq;
    r.parent_turn_key = st.turn_key;
    r.parent_step_key = st.key;
    r.level = TrajectoryRow::Level::Cell;
    r.cell_kind = TrajectoryCellKind::Tool;
    r.turn = cur_turn;
    r.step = cur_step;
    r.request_num = st.request_num;
    r.lane = 2;
    r.call_id = cid;
    r.timestamp_ms = ev.time_ms;
    r.role_tag = trText(tr_, english_, L"工具", L"Tool");
    r.type = L"tool/call";
    r.summary = utf::utf8ToWide(targs_preview.empty() ? tname : (tname + " " + targs_preview));
    r.inspector.seq = ev.seq;
    r.inspector.turn = cur_turn;
    r.inspector.step = cur_step;
    r.inspector.request_num = st.request_num;
    r.inspector.timestamp_ms = ev.time_ms;
    r.inspector.event_type = ev.type;
    r.inspector.call_id = cid;
    r.inspector.tool_name = tname;
    r.inspector.has_input = has_args;
    r.inspector.system_prompt = st.sys_prompt;
    r.inspector.tools_json = st.tools_json;
    if (!cid.empty()) call_to_row_idx_[cid] = rows_.size();
    ++rows_[st.row_idx].child_count;
    seq_to_row_indices_[ev.seq].push_back(rows_.size());
    rows_.push_back(std::move(r));
    return;
  }

  if (ev.type == "tool/result" && ev.data.is_object() &&
      ev.data.contains("message") && ev.data["message"].is_object()) {
    const auto& mj = ev.data["message"];
    std::string cid = safeJsonStr(mj, "toolCallId");
    if (cid.empty() && mj.contains("source") && mj["source"].is_object()) {
      cid = safeJsonStr(mj["source"], "callId");
    }
    const bool is_err = safeJsonBool(mj, "isError", false) || ev.data.contains("error");
    std::string out_prev;
    if (!ev.packed_tool_content.empty()) {
      const nlohmann::json unpacked = compat::SessionStore::unpackToolResultContent(ev);
      if (unpacked.is_null()) {
        DSH_LOG_ERROR("trajectory", "Failed to unpack tool/result preview at seq=" + std::to_string(ev.seq));
      } else {
        out_prev = joinTextParts(unpacked, 384);
      }
    } else if (mj.contains("content")) {
      out_prev = joinTextParts(mj["content"], 384);
    }
    if (!cid.empty()) {
      if (auto it = call_to_row_idx_.find(cid); it != call_to_row_idx_.end() && it->second < rows_.size()) {
        auto& tr = rows_[it->second];
        tr.is_error = is_err;
        if (ev.time_ms > 0 && tr.timestamp_ms > 0) {
          tr.duration_ms = std::max<int64_t>(0, ev.time_ms - tr.timestamp_ms);
          tr.inspector.duration_ms = tr.duration_ms;
        }
        tr.inspector.result_seq = ev.seq;
        tr.inspector.is_error = is_err;
        tr.inspector.has_output = !out_prev.empty();
        const std::string prev = collapsePreviewUtf8(out_prev, 56);
        if (!prev.empty()) {
          tr.summary += L"  →  " + utf::utf8ToWide(prev);
        }
      }
    }
  }
}

size_t TrajectoryProjector::appendSubToolCall(uint64_t seq,
                                              int64_t time_ms,
                                              int turn,
                                              int step,
                                              const std::string& sub_call_id,
                                              const std::string& tool_name,
                                              const std::string& summary_utf8,
                                              const std::string& raw_args_utf8) {
  ensureStepRow(turn, step, seq, time_ms);
  const auto& st = steps_[{turn <= 0 ? 1 : turn, step <= 0 ? 1 : step}];
  TrajectoryRow r;
  r.seq = seq;
  r.parent_turn_key = st.turn_key;
  r.parent_step_key = st.key;
  r.level = TrajectoryRow::Level::SubCell;
  r.cell_kind = TrajectoryCellKind::SubTool;
  r.turn = st.turn;
  r.step = st.step;
  r.request_num = st.request_num;
  r.lane = 2;
  r.call_id = sub_call_id;
  r.timestamp_ms = time_ms;
  r.role_tag = L"PTC";
  r.type = L"subtool";
  r.summary = L"↳ " + utf::utf8ToWide(tool_name + (summary_utf8.empty() ? "" : (" " + summary_utf8)));
  r.inspector.seq = seq;
  r.inspector.turn = st.turn;
  r.inspector.step = st.step;
  r.inspector.request_num = st.request_num;
  r.inspector.timestamp_ms = time_ms;
  r.inspector.event_type = "tool/ptc-dispatch";
  r.inspector.call_id = sub_call_id;
  r.inspector.tool_name = tool_name;
  r.inspector.has_input = !raw_args_utf8.empty();
  const size_t idx = rows_.size();
  rows_.push_back(std::move(r));
  return idx;
}

void TrajectoryProjector::settleSubToolCall(size_t row_idx,
                                            uint64_t end_seq,
                                            int64_t end_time_ms,
                                            bool is_error,
                                            const std::string& output_utf8,
                                            const std::string& preview_utf8) {
  if (row_idx >= rows_.size()) return;
  auto& r = rows_[row_idx];
  r.is_error = is_error;
  r.inspector.result_seq = end_seq;
  r.inspector.is_error = is_error;
  r.inspector.has_output = !output_utf8.empty();
  if (end_time_ms > 0 && r.timestamp_ms > 0) {
    r.duration_ms = std::max<int64_t>(0, end_time_ms - r.timestamp_ms);
    r.inspector.duration_ms = r.duration_ms;
  }
  if (!preview_utf8.empty()) {
    r.summary += L"  →  " + utf::utf8ToWide(preview_utf8);
  }
}

bool TrajectoryProjector::collectRowDetail(const compat::SessionEvent& ev,
                                           uint64_t seq,
                                           uint64_t result_seq,
                                           TrajectoryRowDetail& detail) {
  if ((ev.seq == seq || (result_seq != 0 && ev.seq == result_seq)) && !ev.packed_tool_content.empty()) {
    compat::SessionEvent unpacked = ev;
    if (!compat::SessionStore::restoreToolResultContentInPlace(unpacked)) {
      return ev.seq < std::max(seq, result_seq);
    }
    return collectRowDetail(unpacked, seq, result_seq, detail);
  }
  const uint64_t max_seq = std::max(seq, result_seq);
  if (ev.seq == seq) {
    detail.raw_json = safeDumpPretty(ev.data, 65536);
    if (ev.type == "system/message" || ev.type == "developer/message" || ev.type == "user/message") {
      std::string txt;
      if (ev.data.is_object() && ev.data.contains("content")) txt = joinTextParts(ev.data["content"], 65536);
      else if (ev.data.is_object() && ev.data.contains("message") && ev.data["message"].is_object() &&
               ev.data["message"].contains("content")) {
        txt = joinTextParts(ev.data["message"]["content"], 65536);
      }
      detail.rendered_markdown = txt;
      detail.input_text = std::move(txt);
    } else if (ev.type == "assistant/message") {
      std::string md;
      if (ev.data.is_object() && ev.data.contains("message") && ev.data["message"].is_object() &&
          ev.data["message"].contains("content")) {
        md = joinTextParts(ev.data["message"]["content"], 65536);
      } else if (ev.data.is_object() && ev.data.contains("content")) {
        md = joinTextParts(ev.data["content"], 65536);
      }
      detail.rendered_markdown = md;
      detail.output_text = std::move(md);
    } else if (ev.type == "tool/call" && ev.data.is_object() && ev.data.contains("arguments")) {
      const std::string a = ev.data["arguments"].is_string()
                                ? ev.data["arguments"].get<std::string>()
                                : safeDumpPretty(ev.data["arguments"], 65536);
      detail.input_text = utf::capUtf8Prefix(a, 65536);
    } else if ((ev.type == "tool/ptc-dispatch-start" || ev.type == "tool/ptc-dispatch") && ev.data.is_object()) {
      if (ev.data.contains("arguments")) {
        const std::string a = ev.data["arguments"].is_string()
                                  ? ev.data["arguments"].get<std::string>()
                                  : safeDumpPretty(ev.data["arguments"], 65536);
        detail.input_text = utf::capUtf8Prefix(a, 65536);
      }
      if (ev.data.contains("content")) {
        detail.output_text = joinTextParts(ev.data["content"], 65536);
      } else if (ev.data.contains("output") && ev.data["output"].is_string()) {
        detail.output_text = utf::capUtf8Prefix(ev.data["output"].get_ref<const std::string&>(), 65536);
      }
    }
  }
  if (result_seq != 0 && ev.seq == result_seq && ev.data.is_object()) {
    if (ev.data.contains("message") && ev.data["message"].is_object() &&
        ev.data["message"].contains("content")) {
      detail.output_text = joinTextParts(ev.data["message"]["content"], 65536);
    } else if (ev.type == "tool/ptc-dispatch") {
      if (ev.data.contains("content")) {
        detail.output_text = joinTextParts(ev.data["content"], 65536);
      } else if (ev.data.contains("output") && ev.data["output"].is_string()) {
        detail.output_text = utf::capUtf8Prefix(ev.data["output"].get_ref<const std::string&>(), 65536);
      }
    }
  }
  return ev.seq < max_seq;
}

void TrajectoryProjector::markShadowedRange(uint64_t start_seq, uint64_t end_seq) {
  for (auto& r : rows_) {
    if (r.level >= TrajectoryRow::Level::Cell && r.seq >= start_seq && r.seq <= end_seq &&
        r.cell_kind != TrajectoryCellKind::System && r.cell_kind != TrajectoryCellKind::Compacted) {
      r.compacted = true;
      r.inspector.shadowed_by_compaction = true;
    }
  }
}

void TrajectoryProjector::markShadowedSeqs(const std::vector<uint64_t>& seqs) {
  for (uint64_t s : seqs) {
    if (auto it = seq_to_row_indices_.find(s); it != seq_to_row_indices_.end()) {
      for (size_t idx : it->second) {
        if (idx < rows_.size()) {
          rows_[idx].compacted = true;
          rows_[idx].inspector.shadowed_by_compaction = true;
        }
      }
    }
  }
}

std::vector<TrajectoryRow> TrajectoryProjector::finish() {
  const size_t n = rows_.size();
  if (n == 0) return {};

  int64_t max_dur = 1;
  int64_t total_active_dur = 0;
  for (const auto& r : rows_) {
    max_dur = std::max<int64_t>(max_dur, r.duration_ms);
    if (r.level >= TrajectoryRow::Level::Cell) {
      total_active_dur += std::max<int64_t>(20, r.duration_ms);
    }
  }
  total_active_dur = std::max<int64_t>(1, total_active_dur);
  const int64_t wall_span = (max_time_ms_ > min_time_ms_) ? (max_time_ms_ - min_time_ms_) : 1;
  const float seq_w = std::max(0.03f, 1.f / static_cast<float>(std::max<size_t>(12, n)));

  int64_t packed_cursor = 0;
  for (size_t i = 0; i < n; ++i) {
    auto& r = rows_[i];
    r.rel_start = n > 1 ? static_cast<float>(i) / static_cast<float>(n) : 0.f;
    r.rel_width = (r.lane == 1) ? std::max(seq_w, 0.07f) : seq_w;
    r.duration_ratio = std::clamp(static_cast<float>(r.duration_ms) / static_cast<float>(max_dur), 0.03f, 1.f);
    // Duration 模式：按压缩空闲间隔后的累计活跃时长依次排布，避免前后条带重叠
    if (r.level >= TrajectoryRow::Level::Cell) {
      const int64_t eff_d = std::max<int64_t>(20, r.duration_ms);
      r.dur_start = std::clamp(static_cast<float>(packed_cursor) / static_cast<float>(total_active_dur), 0.f, 0.98f);
      r.dur_width = std::clamp(static_cast<float>(eff_d) / static_cast<float>(total_active_dur), 0.015f, 1.f - r.dur_start);
      packed_cursor += eff_d;
    } else {
      r.dur_start = std::clamp(static_cast<float>(packed_cursor) / static_cast<float>(total_active_dur), 0.f, 0.98f);
      r.dur_width = 0.02f;
    }
    if (r.timestamp_ms >= min_time_ms_ && min_time_ms_ < INT64_MAX) {
      r.time_pos = std::clamp(static_cast<float>(r.timestamp_ms - min_time_ms_) / static_cast<float>(wall_span), 0.f, 1.f);
      r.actual_start = r.time_pos;
      r.actual_width = std::clamp(static_cast<float>(std::max<int64_t>(1, r.duration_ms)) / static_cast<float>(wall_span),
                                  0.02f, 1.f - r.actual_start);
    } else {
      r.time_pos = r.rel_start;
      r.actual_start = r.rel_start;
      r.actual_width = r.rel_width;
    }
  }
  rows_.shrink_to_fit();
  turns_.clear();
  steps_.clear();
  call_to_row_idx_.clear();
  seq_to_row_indices_.clear();
  return std::move(rows_);
}

}  // namespace dsh::ui
