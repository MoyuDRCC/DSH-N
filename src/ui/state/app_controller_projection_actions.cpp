#include "ui/state/app_controller.h"

#include "ui/widgets/markdown_image_cache.h"

#include "agent/agent_loop.h"
#include "agent/goal_state.h"
#include "agent/preset_registry.h"
#include "agent/session_manager.h"
#include "agent/surface.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "compat/session_store.h"
#include "plugin/services/action_cards_service.h"
#include "plugin/services/observability_services.h"
#include "plugin/services/worktree_service.h"
#include "ui/model/session_projector.h"
#include "ui/model/trajectory_projector.h"
#include "ui/theme/dsh_theme.h"

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <sstream>
#include <unordered_set>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <malloc.h>
#  include <windows.h>
#  include <shellapi.h>
#endif

#include "ui/state/app_controller_projection_internal.h"

namespace dsh::ui {

namespace {

std::string trimAsciiCopy(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return std::string(s);
}

bool isCanonicalFeedbackCategory(std::string_view c) {
  return c == "task-result" || c == "instruction-following" || c == "product-interaction" ||
         c == "service-stability" || c == "resource-cost" || c == "security-privacy-permission" ||
         c == "other";
}

// 计算包裹内容所需的最小安全反引号围栏长度（避免正文内 ``` 破坏导出的 Markdown）
std::wstring minFenceFor(std::wstring_view text) {
  size_t max_run = 2;
  size_t run = 0;
  for (wchar_t ch : text) {
    if (ch == L'`') {
      ++run;
      if (run > max_run) max_run = run;
    } else {
      run = 0;
    }
  }
  return std::wstring(max_run + 1, L'`');
}

// 转义可能提前闭合外层 <details>/<summary> 的 HTML 标签
std::wstring escapeDetailsTags(std::wstring s) {
  auto replaceAll = [&](std::wstring_view from, std::wstring_view to) {
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::wstring::npos) {
      s.replace(pos, from.size(), to);
      pos += to.size();
    }
  };
  replaceAll(L"</details>", L"&lt;/details&gt;");
  replaceAll(L"<summary>", L"&lt;summary&gt;");
  replaceAll(L"</summary>", L"&lt;/summary&gt;");
  return s;
}

}  // namespace

// 统一异步写入非 Surface 会话领域事件：经 sessionStrandFor(sid) 串行执行，冷写同步失效缓存并触发 OTLP 反馈上报
void AppController::appendSessionEventAsync(std::string session_id,
                                            std::filesystem::path log_path,
                                            std::string event_type,
                                            nlohmann::json data,
                                            std::function<void(bool)> on_done,
                                            std::function<void(bool, compat::SessionSeq)> on_persisted) {
  mutateSessionOnStrand(
      std::move(session_id), std::move(log_path),
      [et = event_type, payload = data, persisted_cb = on_persisted](
          const std::shared_ptr<agent::AgentLoop>& live) mutable {
        bool ok = false;
        compat::SessionSeq assigned_seq = 0;
        if (auto r = live->appendDomainEventWithSeq(et, std::move(payload)); r) {
          ok = true;
          assigned_seq = r.value();
        }
        if (persisted_cb) persisted_cb(ok, assigned_seq);
        return ok;
      },
      [et = std::move(event_type), payload = std::move(data)](
          const compat::SessionHeader&, compat::SessionSeq next_seq) mutable {
        return std::vector<compat::SessionEvent>{
            compat::SessionEvent{et, next_seq, nowEpochMs(), std::move(payload)},
        };
      },
      std::move(on_done),
      std::move(on_persisted));
}

// 将当前活跃会话导出为安全转义的 Markdown 文本（动态围栏长度、保留引用/附件/工具入参与结果、剥离 action-card）
static void appendMarkdown(std::wstring& body_md, const std::vector<ChatDisplayItem>& items) {
  for (const auto& item : items) {
    if (item.kind == ChatDisplayItem::Kind::User || item.kind == ChatDisplayItem::Kind::Steering) {
      std::wstring sec;
      if (!item.quoted_text.empty()) {
        std::wistringstream qss(item.quoted_text);
        std::wstring qline;
        while (std::getline(qss, qline)) {
          if (!qline.empty() && qline.back() == L'\r') qline.pop_back();
          sec += L"> " + qline + L"\n";
        }
        sec += L"\n";
      }
      if (!item.body.empty()) sec += item.body + L"\n\n";
      if (!item.attachments.empty()) {
        for (const auto& att : item.attachments) {
          const std::wstring label = !att.file_name.empty() ? att.file_name : L"attachment";
          sec += L"- [" + label + L"]\n";
        }
        sec += L"\n";
      }
      if (!sec.empty()) body_md += L"## User\n\n" + sec;
    } else if (item.kind == ChatDisplayItem::Kind::Assistant) {
      if (item.body.empty()) continue;
      const auto extracted = plugin::extractActionCardFences(utf::wideToUtf8(item.body), "export", false);
      const std::wstring cleaned = utf::utf8ToWide(extracted.cleaned_markdown);
      if (cleaned.empty()) continue;
      body_md += L"## Assistant\n\n" + cleaned + L"\n\n";
    } else if (item.kind == ChatDisplayItem::Kind::ToolCall) {
      const std::wstring summary = !item.tool_summary.empty() ? item.tool_summary : item.title;
      if (summary.empty()) continue;
      const std::wstring status_tag = item.is_error ? L" [ERROR]" : L"";
      body_md += L"<details>\n<summary>" + escapeDetailsTags(summary + status_tag) + L"</summary>\n\n";
      if (!item.tool_args_utf8.empty()) {
        const std::wstring args_w = escapeDetailsTags(utf::utf8ToWide(item.tool_args_utf8));
        const std::wstring fence = minFenceFor(args_w);
        body_md += fence + L"json\n" + args_w + L"\n" + fence + L"\n\n";
      }
      if (!item.tool_output_utf8.empty()) {
        const std::wstring out_w = escapeDetailsTags(utf::utf8ToWide(utf::capUtf8Prefix(item.tool_output_utf8, 16384)));
        const std::wstring fence = minFenceFor(out_w);
        body_md += fence + L"\n" + out_w + L"\n" + fence + L"\n\n";
      }
      body_md += L"</details>\n\n";
    }
  }
}

void AppController::copyActiveSessionAsMarkdown() {
  std::wstring header;
  if (!active_session_title_.empty()) header = L"# " + active_session_title_ + L"\n\n";
  if (!active_log_path_.empty()) header += L"> Session file: `" + active_log_path_.wstring() + L"`\n\n";
  auto finish = [self = shared_from_this(), header = std::move(header)](std::wstring body) {
    if (body.empty()) {
      self->showSidebarToast(std::wstring(self->tr(L"当前会话暂无可复制的正文内容", L"No conversation content to copy")),
                             ToastTone::Neutral);
      return;
    }
    body.insert(0, header);
    self->copyTextWithToast(body, std::wstring(self->tr(L"已复制为 Markdown", L"Copied as Markdown")));
  };
  std::wstring tail;
  const bool middle = hasLaterTurns() && !active_log_path_.empty();
  if (!middle) appendMarkdown(tail, active_items_);
  if (!middle && (active_unloaded_turn_count_ <= 0 || active_loaded_from_turn_ <= 1 || active_log_path_.empty())) {
    finish(std::move(tail));
    return;
  }

  // 已裁剪的历史在后台逐页转换，保留点击时的尾部内容，避免导出时展开整个聊天视图。
  const auto sid = active_session_id_;
  auto opts = makeOptsFromPrefs(liveProjectionPrefs(), sid, utf::wideToUtf8(active_workspace_w_),
                                tools_.get(), false, false, false, 0, active_session_origin_,
                                resolveHeaderPresetForId(sid), projectionTr());
  opts.forced_max_human_turn = active_max_human_turn_;
  pool_.post([self = shared_from_this(), sid, path = active_log_path_, end = middle ? INT_MAX : active_loaded_from_turn_,
              opts = std::move(opts), tail = std::move(tail), finish = std::move(finish)]() mutable {
    auto fail = [&](std::string message) {
      self->postUi([self, message = utf::utf8ToWide(message)] {
        self->showSidebarToast(message, ToastTone::Warning);
      }, el::PostScope::Recompose);
    };
    auto index = self->findCachedSessionIndex(path);
    if (!index) {
      auto scan = self->session_store_->scanSessionIndexed(path, {});
      if (!scan) return fail(scan.error().message);
      index = std::move(scan.value());
      self->storeCachedSessionIndex(index);
    }
    std::wstring body;
    for (size_t i = 0; i < index->turns.size() && index->turns[i].turn < end;) {
      const int first = index->turns[i].turn;
      size_t bytes = index->turns[i++].raw_bytes;
      while (i < index->turns.size() && index->turns[i].turn < end &&
             bytes + index->turns[i].raw_bytes <= opts.tail_raw_byte_budget) {
        bytes += index->turns[i++].raw_bytes;
      }
      auto page = SessionViewProjector::projectTurnRangeFromIndex(
          *self->session_store_, *index, first, index->turns[i - 1].turn, opts);
      if (!page) return fail(page.error().message);
      appendMarkdown(body, page.value().items);
    }
    body += tail;
    self->postUi([self, sid, body = std::move(body), finish = std::move(finish)]() mutable {
      if (self->active_session_id_ == sid) finish(std::move(body));
    }, el::PostScope::Recompose);
  });
}

// 在系统文件管理器中定位并选中目标文件（canonical 失败时保留工作区拼接路径并规范分隔符）
void AppController::revealPathInFileManager(std::wstring_view path) {
  if (path.empty()) return;
  std::filesystem::path target(path);
  if (target.is_relative() && !active_workspace_w_.empty() && !active_workspace_w_.starts_with(L"ssh://")) {
    target = std::filesystem::path(active_workspace_w_) / target;
  }
  std::error_code ec;
  const auto canonical = std::filesystem::weakly_canonical(target, ec);
  if (!ec && !canonical.empty()) target = canonical;
  target.make_preferred();
#ifdef _WIN32
  std::wstring arg = L"/select,\"" + target.wstring() + L"\"";
  ::ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
#else
  openExternalPath(target.parent_path().wstring());
#endif
}

// 记录会话级反馈（校验合法分类枚举、统一 8192 字节截断，按目标会话落盘并按需同批写入命令审计）
void AppController::recordSessionFeedback(std::vector<std::string> categories,
                                          std::string note,
                                          std::string target_session_id,
                                          bool record_audit,
                                          std::string raw_input,
                                          std::function<void(bool)> on_done) {
  std::string sid = std::move(target_session_id);
  if (sid.empty() && pending_feedback_modal_.has_value() && !pending_feedback_modal_->target_session_id.empty()) {
    sid = pending_feedback_modal_->target_session_id;
  }
  if (sid.empty()) sid = active_session_id_;

  std::filesystem::path log_path;
  if (sid == active_session_id_) {
    log_path = active_log_path_;
  } else {
    for (const auto& r : sessions_) {
      if (r.id == sid) {
        log_path = r.log_path;
        break;
      }
    }
  }
  if (sid.empty() && log_path.empty()) {
    showSidebarToast(std::wstring(tr(L"请先打开或发送一个会话后再提交反馈",
                                     L"Start or open a session before submitting feedback")),
                     ToastTone::Neutral);
    if (on_done) on_done(false);
    return;
  }
  const std::string trimmed = utf::capUtf8Prefix(trimAsciiCopy(note), 8192);
  nlohmann::json data = nlohmann::json::object();
  if (!trimmed.empty()) data["text"] = trimmed;
  if (!categories.empty() && isCanonicalFeedbackCategory(categories.front())) {
    data["category"] = categories.front();
  }
  auto self = shared_from_this();
  if (!record_audit) {
    appendSessionEventAsync(
        std::move(sid), std::move(log_path), "feedback/record", std::move(data),
        [self, cb = std::move(on_done)](bool ok) mutable {
          self->showSidebarToast(
              ok ? std::wstring(self->tr(L"感谢您的反馈", L"Thank you for your feedback"))
                 : std::wstring(self->tr(L"反馈保存失败，请稍后重试", L"Failed to save feedback")),
              ok ? ToastTone::Success : ToastTone::Warning);
          if (cb) cb(ok);
        });
    return;
  }

  mutateSessionOnStrand(
      std::move(sid), std::move(log_path),
      [data, trimmed, raw_input](const std::shared_ptr<agent::AgentLoop>& live) {
        auto audit = makeCommandAuditEvents(0, nowEpochMs(), {}, "feedback", trimmed, raw_input, true,
                                            "Feedback recorded");
        auto r1 = live->appendDomainEvent("command/run", std::move(audit[0].data));
        auto r2 = live->appendDomainEvent("feedback/record", data);
        if (!r2) {
          audit[1].data["kind"] = "error";
          audit[1].data["text"] = "Failed to save feedback";
        }
        auto r3 = live->appendDomainEvent("command/done", std::move(audit[1].data));
        return static_cast<bool>(r1) && static_cast<bool>(r2) && static_cast<bool>(r3);
      },
      [data, trimmed, raw_input](const compat::SessionHeader&, compat::SessionSeq next_seq) {
        const int64_t ts = nowEpochMs();
        auto audit = makeCommandAuditEvents(next_seq, ts, {}, "feedback", trimmed, raw_input, true,
                                            "Feedback recorded");
        audit[1].seq = next_seq + 2;
        return std::vector<compat::SessionEvent>{
            std::move(audit[0]),
            compat::SessionEvent{"feedback/record", next_seq + 1, ts, data},
            std::move(audit[1]),
        };
      },
      [self, cb = std::move(on_done)](bool ok) mutable {
        self->showSidebarToast(
            ok ? std::wstring(self->tr(L"感谢您的反馈", L"Thank you for your feedback"))
               : std::wstring(self->tr(L"反馈保存失败，请稍后重试", L"Failed to save feedback")),
            ok ? ToastTone::Success : ToastTone::Warning);
        if (cb) cb(ok);
      });
}

// 创建或更新当前活跃目标（同批写入 goal/change + 伴随 goal-criteria 与可选命令审计事件）
void AppController::createOrUpdateActiveGoal(std::string objective,
                                             std::optional<CommandAuditSpec> audit) {
  objective = trimAsciiCopy(objective);
  if (objective.empty()) return;
  if (active_session_id_.empty() && active_log_path_.empty()) {
    // 空草稿会话直接建会话并自启首轮推进
    dispatchPromptTurn(objective, {}, false, objective);
    return;
  }
  const auto prev_ui_goal = active_goal_;
  const int64_t ts_ms = nowEpochMs();
  const bool creating_fresh = !active_goal_.has_value() || active_goal_->status == "completed";
  agent::GoalRecord next = creating_fresh ? agent::GoalRecord{} : *active_goal_;
  if (creating_fresh) {
    next.id = "goal-" + crypto::randomUuidV4().substr(0, 8);
    next.status = "active";
    next.revision = 1;
    next.rounds_used = 0;
    next.max_rounds = agent::kDefaultMaxGoalRounds;
    next.created_at_ms = ts_ms;
    next.updated_at_ms = ts_ms;
  } else {
    ++next.revision;
    next.updated_at_ms = std::max(next.updated_at_ms, ts_ms);
  }
  next.objective = objective;
  active_goal_ = next;
  notifyUiChanged();

  auto self = shared_from_this();
  const std::string sid = active_session_id_;
  const auto lp = active_log_path_;
  goalStrandFor(sid)->post([self, sid, lp, creating_fresh, objective = std::move(objective),
                            fallback = std::move(next), prev_ui_goal, audit = std::move(audit)]() mutable {
    const int64_t now_ms = nowEpochMs();
    auto buildBatch = [creating_fresh, objective, fallback, now_ms, audit](
                          const std::optional<agent::GoalRecord>& cur)
        -> std::pair<agent::GoalRecord, std::vector<compat::SessionEvent>> {
      agent::GoalRecord merged = fallback;
      std::string op;
      if (cur.has_value() && cur->status != "completed") {
        merged = *cur;
        merged.objective = objective;
        ++merged.revision;
        merged.updated_at_ms = std::max(merged.updated_at_ms, now_ms);
        op = "edit";
      } else {
        merged.id = creating_fresh ? fallback.id : ("goal-" + crypto::randomUuidV4().substr(0, 8));
        merged.objective = objective;
        merged.status = "active";
        merged.revision = 1;
        merged.rounds_used = 0;
        merged.max_rounds = agent::kDefaultMaxGoalRounds;
        merged.created_at_ms = std::min(fallback.created_at_ms, now_ms);
        merged.updated_at_ms = std::max(merged.created_at_ms, now_ms);
        op = "create";
      }
      std::vector<compat::SessionEvent> batch;
      std::vector<compat::SessionEvent> audit_evs;
      if (audit.has_value()) {
        audit_evs = makeCommandAuditEvents(0, merged.updated_at_ms, {}, audit->name, audit->args,
                                           audit->raw_input, true, audit->ok_text);
        batch.push_back(std::move(audit_evs[0]));
      }
      batch.push_back({"goal/change", 0, merged.updated_at_ms,
                       agent::buildGoalChangeSnapshotData(op, merged, merged.updated_at_ms)});
      if (!merged.criteria.empty()) {
        compat::SessionEvent cev;
        cev.type = std::string(agent::kGoalCriteriaEventType);
        cev.time_ms = merged.updated_at_ms;
        cev.ignorable = true;
        cev.data = agent::buildGoalCriteriaEventData(merged, merged.updated_at_ms);
        batch.push_back(std::move(cev));
      }
      if (audit.has_value()) {
        batch.push_back(std::move(audit_evs[1]));
      }
      return {std::move(merged), std::move(batch)};
    };

    auto commitOnUi = [self, sid, prev_ui_goal](bool ok,
                                                std::optional<agent::GoalRecord> merged,
                                                std::optional<agent::GoalRecord> cur) {
      self->postUi([self, sid, prev_ui_goal, ok, merged, cur]() {
        if (ok) self->invalidateCachedTailView(sid);
        if (self->active_session_id_ != sid) return;
        if (ok && merged.has_value()) {
          self->active_goal_ = merged;
        } else {
          self->active_goal_ = cur.has_value() ? cur : prev_ui_goal;
          self->showSidebarToast(
              std::wstring(self->tr(L"目标保存失败，请稍后重试", L"Failed to save goal")),
              ToastTone::Warning);
        }
      }, el::PostScope::Recompose);
    };

    if (auto live = self->findLiveAgentFor(sid)) {
      std::optional<agent::GoalRecord> cur_out;
      std::optional<agent::GoalRecord> merged_out;
      auto r = live->mutateGoalEventBatch(
          [&](const std::optional<agent::GoalRecord>& cur) -> std::vector<compat::SessionEvent> {
            cur_out = cur;
            auto [m, batch] = buildBatch(cur);
            merged_out = m;
            return batch;
          });
      const bool ok = r.ok() && r.value();
      if (ok) {
        const auto touched = !live->logPath().empty() ? live->logPath() : lp;
        if (!touched.empty()) self->invalidateCachedSessionIndex(touched);
      }
      commitOnUi(ok, merged_out, cur_out);
    } else if (!lp.empty() && self->session_store_ && !self->shut_down_.load(std::memory_order_acquire)) {
      // 冷会话经由 sessionStrandFor(sid) 串行获取写租约，避免与 dispatchPromptTurn 的 attachForWrite 竞争 SESSION_LOCKED
      self->sessionStrandFor(sid)->post([self, sid, lp, buildBatch = std::move(buildBatch),
                                         commitOnUi = std::move(commitOnUi)]() mutable {
        std::optional<agent::GoalRecord> cur_out;
        std::optional<agent::GoalRecord> merged_out;
        bool ok = false;
        if (auto live2 = self->findLiveAgentFor(sid)) {
          auto r = live2->mutateGoalEventBatch(
              [&](const std::optional<agent::GoalRecord>& cur) -> std::vector<compat::SessionEvent> {
                cur_out = cur;
                auto [m, batch] = buildBatch(cur);
                merged_out = m;
                return batch;
              });
          ok = r.ok() && r.value();
          if (ok) {
            const auto touched = !live2->logPath().empty() ? live2->logPath() : lp;
            if (!touched.empty()) self->invalidateCachedSessionIndex(touched);
          }
        } else {
          std::vector<compat::SessionEvent> goal_evs;
          (void)self->session_store_->scanSession(lp, [&](compat::SessionEvent&& ev) {
            if (ev.type == "goal/change" || ev.type == "goal/update" ||
                ev.type == agent::kGoalCriteriaEventType || ev.type == "user/message") {
              goal_evs.push_back(std::move(ev));
            }
            return true;
          });
          cur_out = agent::reconstructActiveGoal(goal_evs);
          auto [m, batch] = buildBatch(cur_out);
          merged_out = m;
          if (auto wh = self->session_store_->openForWrite(lp); wh) {
            compat::SessionSeq seq = wh.value().nextSeq();
            for (auto& ev : batch) ev.seq = seq++;
            ok = wh.value().appendEvents(std::move(batch)).ok();
            wh.value().close();
            if (ok) self->invalidateCachedSessionIndex(lp);
          }
        }
        commitOnUi(ok, merged_out, cur_out);
      });
    } else {
      commitOnUi(false, std::nullopt, std::nullopt);
    }
  });
}

void AppController::editActiveGoal(std::string objective) {
  if (!active_goal_.has_value()) return;
  createOrUpdateActiveGoal(std::move(objective));
}

// 暂停或恢复活跃目标：同通道原子落盘（含可选命令审计），暂停时取消运行轮次，恢复时唤醒推进
void AppController::setActiveGoalPaused(bool paused, std::optional<CommandAuditSpec> audit) {
  if (!active_goal_.has_value()) return;
  if (paused && active_goal_->status != "active") return;
  if (!paused && active_goal_->status != "paused" && active_goal_->status != "blocked") return;
  if (!paused && active_goal_->rounds_used >= active_goal_->max_rounds) return;
  const auto prev_ui_goal = active_goal_;
  const int64_t ts_ms = nowEpochMs();
  active_goal_->status = paused ? "paused" : "active";
  ++active_goal_->revision;
  active_goal_->updated_at_ms = std::max(active_goal_->updated_at_ms, ts_ms);
  const bool was_running = isAgentRunning();
  const std::string sid = active_session_id_;
  if (paused && was_running) {
    if (interaction_gate_) interaction_gate_->cancelPendingForSession(sid);
    // 覆盖 pre-attach 窗口（尚未挂载 live AgentLoop 时置位 stop_before_attach 阻止后续启动）
    if (auto run = findRunState(sid)) {
      std::scoped_lock rlk(run->mu);
      run->stop_before_attach = true;
    }
  }
  notifyUiChanged();

  auto self = shared_from_this();
  const auto lp = active_log_path_;
  goalStrandFor(sid)->post([self, sid, lp, paused, was_running, prev_ui_goal, audit = std::move(audit)]() mutable {
    const int64_t now_ms = nowEpochMs();
    const std::string op = paused ? "pause" : "resume";
    auto buildTransitionBatch = [paused, now_ms, op, audit](const std::optional<agent::GoalRecord>& cur)
        -> std::pair<std::optional<agent::GoalRecord>, std::vector<compat::SessionEvent>> {
      const bool valid =
          cur.has_value() &&
          ((paused && cur->status == "active") ||
           (!paused && (cur->status == "paused" || cur->status == "blocked") && cur->rounds_used < cur->max_rounds));
      if (!valid) return {std::nullopt, {}};
      agent::GoalRecord merged = *cur;
      merged.status = paused ? "paused" : "active";
      ++merged.revision;
      merged.updated_at_ms = std::max(merged.updated_at_ms, now_ms);
      std::vector<compat::SessionEvent> batch;
      std::vector<compat::SessionEvent> audit_evs;
      if (audit.has_value()) {
        audit_evs = makeCommandAuditEvents(0, merged.updated_at_ms, {}, audit->name, audit->args,
                                           audit->raw_input, true, audit->ok_text);
        batch.push_back(std::move(audit_evs[0]));
      }
      batch.push_back({"goal/change", 0, merged.updated_at_ms,
                       agent::buildGoalChangeSnapshotData(op, merged, merged.updated_at_ms)});
      if (audit.has_value()) batch.push_back(std::move(audit_evs[1]));
      return {std::move(merged), std::move(batch)};
    };

    auto finishOnUi = [self, sid, paused, was_running, prev_ui_goal](
                          bool write_ok, bool valid, std::optional<agent::GoalRecord> merged,
                          std::optional<agent::GoalRecord> cur) {
      self->postUi([self, sid, paused, was_running, prev_ui_goal, write_ok, valid, merged, cur]() {
        if (write_ok) self->invalidateCachedTailView(sid);
        if (self->active_session_id_ != sid) return;
        if (write_ok && merged.has_value()) {
          self->active_goal_ = merged;
          if (!paused && !was_running && !self->isAgentRunning() && self->active_goal_->status == "active") {
            const std::string prefix = self->isEnglish() ? "Continue working on the current goal: "
                                                         : "继续推进当前目标：";
            self->sendQuickPrompt(utf::utf8ToWide(prefix + merged->objective));
          }
        } else {
          self->active_goal_ = cur.has_value() ? cur : prev_ui_goal;
          if (valid && !write_ok) {
            self->showSidebarToast(
                std::wstring(self->tr(L"目标状态更新失败，请稍后重试", L"Failed to update goal state")),
                ToastTone::Warning);
          }
        }
      }, el::PostScope::Recompose);
    };

    if (auto live = self->findLiveAgentFor(sid)) {
      std::optional<agent::GoalRecord> cur_out;
      std::optional<agent::GoalRecord> next_out;
      bool valid_out = false;
      auto r = live->mutateGoalEventBatch([&](const std::optional<agent::GoalRecord>& cur) {
        cur_out = cur;
        auto [m, batch] = buildTransitionBatch(cur);
        valid_out = m.has_value();
        next_out = std::move(m);
        return batch;
      });
      const bool write_ok = r.ok() && r.value();
      if (write_ok) {
        const auto touched = !live->logPath().empty() ? live->logPath() : lp;
        if (!touched.empty()) self->invalidateCachedSessionIndex(touched);
      }
      if (write_ok && paused && was_running) {
        live->cancel({agent::AgentCancelCause::Kind::User, "goal paused"});
      }
      finishOnUi(write_ok, valid_out, next_out, cur_out);
    } else if (!lp.empty() && self->session_store_ && !self->shut_down_.load(std::memory_order_acquire)) {
      self->sessionStrandFor(sid)->post([self, sid, lp, paused, was_running,
                                         buildTransitionBatch = std::move(buildTransitionBatch),
                                         finishOnUi = std::move(finishOnUi)]() mutable {
        bool write_ok = false;
        std::optional<agent::GoalRecord> cur_out;
        std::optional<agent::GoalRecord> next_out;
        bool valid_out = false;
        if (auto live2 = self->findLiveAgentFor(sid)) {
          auto r = live2->mutateGoalEventBatch([&](const std::optional<agent::GoalRecord>& cur) {
            cur_out = cur;
            auto [m, batch] = buildTransitionBatch(cur);
            valid_out = m.has_value();
            next_out = std::move(m);
            return batch;
          });
          write_ok = r.ok() && r.value();
          if (write_ok) {
            const auto touched = !live2->logPath().empty() ? live2->logPath() : lp;
            if (!touched.empty()) self->invalidateCachedSessionIndex(touched);
          }
          if (write_ok && paused && was_running) {
            live2->cancel({agent::AgentCancelCause::Kind::User, "goal paused"});
          }
        } else {
          std::vector<compat::SessionEvent> goal_evs;
          (void)self->session_store_->scanSession(lp, [&](compat::SessionEvent&& ev) {
            if (ev.type == "goal/change" || ev.type == "goal/update" ||
                ev.type == agent::kGoalCriteriaEventType || ev.type == "user/message") {
              goal_evs.push_back(std::move(ev));
            }
            return true;
          });
          cur_out = agent::reconstructActiveGoal(goal_evs);
          auto [m, batch] = buildTransitionBatch(cur_out);
          valid_out = m.has_value();
          next_out = std::move(m);
          if (!batch.empty()) {
            if (auto wh = self->session_store_->openForWrite(lp); wh) {
              compat::SessionSeq seq = wh.value().nextSeq();
              for (auto& ev : batch) ev.seq = seq++;
              write_ok = wh.value().appendEvents(std::move(batch)).ok();
              wh.value().close();
              if (write_ok) self->invalidateCachedSessionIndex(lp);
            }
          }
        }
        finishOnUi(write_ok, valid_out, next_out, cur_out);
      });
    } else {
      finishOnUi(false, false, std::nullopt, std::nullopt);
    }
  });
}

// 清除活跃目标：活跃会话经 goalStrandFor 同批原子落盘（含可选命令审计）并立即中止轮次，冷会话经 sessionStrandFor 串行写盘
void AppController::clearActiveGoal(std::optional<CommandAuditSpec> audit) {
  if (!active_goal_.has_value()) return;
  const auto prev_ui_goal = active_goal_;
  const bool was_running = isAgentRunning();
  const std::string sid = active_session_id_;
  if (was_running) {
    if (interaction_gate_) interaction_gate_->cancelPendingForSession(sid);
    if (auto run = findRunState(sid)) {
      std::scoped_lock rlk(run->mu);
      run->stop_before_attach = true;
    }
  }
  active_goal_.reset();
  notifyUiChanged();

  auto self = shared_from_this();
  const auto lp = active_log_path_;
  goalStrandFor(sid)->post([self, sid, lp, was_running, prev_ui_goal, audit = std::move(audit)]() mutable {
    const int64_t now_ms = nowEpochMs();
    auto buildClearBatch = [now_ms, audit](const std::optional<agent::GoalRecord>& cur)
        -> std::vector<compat::SessionEvent> {
      if (!cur.has_value()) return {};
      agent::GoalRecord cleared = *cur;
      cleared.status = "cancelled";
      ++cleared.revision;
      const int64_t cleared_at = std::max(cleared.updated_at_ms, now_ms);
      cleared.updated_at_ms = cleared_at;
      std::vector<compat::SessionEvent> batch;
      std::vector<compat::SessionEvent> audit_evs;
      if (audit.has_value()) {
        audit_evs = makeCommandAuditEvents(0, cleared_at, {}, audit->name, audit->args,
                                           audit->raw_input, true, audit->ok_text);
        batch.push_back(std::move(audit_evs[0]));
      }
      batch.push_back({"goal/change", 0, cleared_at, agent::buildGoalClearData(cleared, cleared_at)});
      if (audit.has_value()) batch.push_back(std::move(audit_evs[1]));
      return batch;
    };

    auto finishClearOnUi = [self, sid, prev_ui_goal](bool ok, std::optional<agent::GoalRecord> cur) {
      if (ok) {
        self->postUi([self, sid]() {
          self->invalidateCachedTailView(sid);
        }, el::PostScope::CallbackOnly);
        return;
      }
      if (!cur.has_value()) return;
      self->postUi([self, sid, cur, prev_ui_goal]() {
        if (self->active_session_id_ != sid) return;
        self->active_goal_ = cur.has_value() ? cur : prev_ui_goal;
        self->showSidebarToast(
            std::wstring(self->tr(L"清除目标失败，请稍后重试", L"Failed to clear goal")),
            ToastTone::Warning);
      }, el::PostScope::Recompose);
    };

    if (auto live = self->findLiveAgentFor(sid)) {
      std::optional<agent::GoalRecord> latest_cur;
      auto r = live->mutateGoalEventBatch([&](const std::optional<agent::GoalRecord>& c) {
        latest_cur = c;
        return buildClearBatch(c);
      });
      const bool ok = r.ok() && r.value();
      if (ok) {
        const auto touched = !live->logPath().empty() ? live->logPath() : lp;
        if (!touched.empty()) self->invalidateCachedSessionIndex(touched);
      }
      if (ok && was_running) {
        live->cancel({agent::AgentCancelCause::Kind::User, "goal cleared"});
      }
      finishClearOnUi(ok, latest_cur);
    } else if (!lp.empty() && self->session_store_ && !self->shut_down_.load(std::memory_order_acquire)) {
      self->sessionStrandFor(sid)->post([self, sid, lp, was_running, buildClearBatch,
                                         finishClearOnUi = std::move(finishClearOnUi)]() mutable {
        std::optional<agent::GoalRecord> latest_cur;
        bool ok = false;
        if (auto live2 = self->findLiveAgentFor(sid)) {
          auto r = live2->mutateGoalEventBatch([&](const std::optional<agent::GoalRecord>& c) {
            latest_cur = c;
            return buildClearBatch(c);
          });
          ok = r.ok() && r.value();
          if (ok) {
            const auto touched = !live2->logPath().empty() ? live2->logPath() : lp;
            if (!touched.empty()) self->invalidateCachedSessionIndex(touched);
          }
          if (ok && was_running) {
            live2->cancel({agent::AgentCancelCause::Kind::User, "goal cleared"});
          }
        } else {
          std::vector<compat::SessionEvent> goal_evs;
          (void)self->session_store_->scanSession(lp, [&](compat::SessionEvent&& ev) {
            if (ev.type == "goal/change" || ev.type == "goal/update" ||
                ev.type == agent::kGoalCriteriaEventType || ev.type == "user/message") {
              goal_evs.push_back(std::move(ev));
            }
            return true;
          });
          latest_cur = agent::reconstructActiveGoal(goal_evs);
          auto batch = buildClearBatch(latest_cur);
          if (!batch.empty()) {
            if (auto wh = self->session_store_->openForWrite(lp); wh) {
              compat::SessionSeq seq = wh.value().nextSeq();
              for (auto& ev : batch) ev.seq = seq++;
              ok = wh.value().appendEvents(std::move(batch)).ok();
              wh.value().close();
              if (ok) self->invalidateCachedSessionIndex(lp);
            }
          }
        }
        finishClearOnUi(ok, latest_cur);
      });
    } else {
      finishClearOnUi(false, prev_ui_goal);
    }
  });
}

// 响应 /goal [<objective>|pause|resume|clear|edit <objective>] 斜杠命令（审计与目标变更同通道原子落盘）
void AppController::handleGoalSlashCommand(std::string_view raw_args,
                                           std::vector<std::wstring> attachments,
                                           bool record_audit,
                                           std::string raw_input) {
  const std::string args = trimAsciiCopy(raw_args);
  if (args.empty()) {
    if (active_goal_.has_value()) {
      showSidebarToast(
          std::wstring(tr(L"当前目标：", L"Current goal: ")) + utf::utf8ToWide(active_goal_->objective),
          ToastTone::Neutral);
    } else {
      showSidebarToast(
          std::wstring(tr(L"用法：/goal <目标描述> | /goal pause | resume | clear",
                          L"Usage: /goal <objective> | /goal pause | resume | clear")),
          ToastTone::Neutral);
    }
    return;
  }
  auto makeAudit = [&](std::string sub_args, std::string ok_text) -> std::optional<CommandAuditSpec> {
    if (!record_audit) return std::nullopt;
    const std::string raw = raw_input.empty() ? ("/goal " + sub_args) : raw_input;
    return CommandAuditSpec{"goal", std::move(sub_args), raw, std::move(ok_text)};
  };
  if (args == "pause") {
    if (active_goal_.has_value()) {
      setActiveGoalPaused(true, makeAudit("pause", "Goal paused"));
    } else {
      showSidebarToast(std::wstring(tr(L"当前没有活跃目标", L"No active goal")), ToastTone::Neutral);
    }
    return;
  }
  if (args == "resume") {
    if (active_goal_.has_value()) {
      setActiveGoalPaused(false, makeAudit("resume", "Goal resumed"));
    } else {
      showSidebarToast(std::wstring(tr(L"当前没有活跃目标", L"No active goal")), ToastTone::Neutral);
    }
    return;
  }
  if (args == "clear") {
    if (active_goal_.has_value()) {
      clearActiveGoal(makeAudit("clear", "Goal cleared"));
    } else {
      showSidebarToast(std::wstring(tr(L"当前没有活跃目标", L"No active goal")), ToastTone::Neutral);
    }
    return;
  }
  if (args.starts_with("edit ")) {
    const std::string next = trimAsciiCopy(args.substr(5));
    if (!next.empty()) {
      createOrUpdateActiveGoal(next, makeAudit(args, "Goal updated"));
    }
    return;
  }
  // 空草稿自动建会话，空闲已有会话直接写入目标并启动 Round 1 推进（完整携带附件）
  if (active_session_id_.empty() || !isAgentRunning()) {
    dispatchPromptTurn(args, std::move(attachments), false, args);
    return;
  }
  createOrUpdateActiveGoal(args, makeAudit(args, "Goal updated"));
  if (!attachments.empty()) {
    (void)tryEnqueueRunningTurn(args, agent::InboxTarget::NextTurn, std::move(attachments));
  }
}

void AppController::pickAndAddAttachments() {
  pickAndAddAttachmentsForSession(active_session_id_);
}

void AppController::addPendingAttachment(std::wstring path) {
  addPendingAttachmentForSession(active_session_id_, std::move(path));
}

void AppController::addDroppedFiles(const std::vector<std::wstring>& paths) {
  addDroppedFilesForSession(active_session_id_, paths);
}

void AppController::removePendingAttachment(size_t index) {
  removePendingAttachmentForSession(active_session_id_, index);
}

}  // namespace dsh::ui
