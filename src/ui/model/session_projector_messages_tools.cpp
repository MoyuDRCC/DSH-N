#include "ui/model/session_projector.h"

#include "base/utf.h"
#include "llm/types.h"

#include <algorithm>
#include <sstream>

namespace dsh::ui {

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
      // tool/result.error 结构化保留 name/code/reason：Auto 未执行为单一真源，旧日志缺该对象时仍按 summary 前缀兜底
      if (ev.data.contains("error") && ev.data["error"].is_object()) {
        const auto& err = ev.data["error"];
        target.tool_error_name = utf::utf8ToWide(safeJsonStr(err, "name"));
        target.tool_error_code = utf::utf8ToWide(safeJsonStr(err, "code"));
        target.tool_error_reason = utf::utf8ToWide(safeJsonStr(err, "reason"));
      }
      if (target.tool_name == L"run_code" || target.tool_name == L"cua_run_code") {
        ptc_agg_.settleParent(cid);
      }
      if (target.tool_has_plan_review) {
        target.collapsed = false;
      }
      // 记录本轮成功创建的定时任务，供 TurnTail 独立展示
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


}  // namespace dsh::ui
