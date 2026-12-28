// AppController 自动化定时任务领域协调器（同步视图模型、草稿持久化、CRUD 与 Toast 反馈）
#include "ui/state/app_controller.h"

#include "agent/multi/schedule_service.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "ui/views/schedules/schedule_format.h"

#include <algorithm>
#include <unordered_set>
#include <utility>

namespace dsh::ui {

void AppController::syncScheduledItemsFromService() {
  scheduled_items_view_.clear();
  for (auto& s : sessions_) s.has_schedule = false;
  if (!schedule_service_) return;

  const auto limits = schedule_service_->deliveryLimits();
  std::unordered_set<std::string> active_sched_sessions;
  for (const auto& r : schedule_service_->list()) {
    ScheduledItemView v;
    v.id = r.id;
    v.session_id = r.target.kind == "new" ? std::string{} : r.target.session_id;
    if (v.session_id.empty() && r.target.kind != "new") v.session_id = r.session_id;
    v.title = utf::utf8ToWide(r.title);
    v.prompt = utf::utf8ToWide(r.prompt);
    v.interval_sec = r.interval_sec;
    v.runs_done = r.runs_done;
    v.next_run_ms = r.timing.scheduled_at_ms;
    v.recurring = r.recurring;
    v.paused = r.paused;
    v.finished = r.finished;
    v.rule_kind = agent::scheduleRuleKindName(r.timing.kind);
    v.target_kind = r.target.kind;
    v.target_cwd = r.target.create_cwd.value_or("");
    v.target_preset = r.target.create_preset.value_or("");
    v.target_destination_kind = r.target.destination_kind;
    v.target_workspace_id = r.target.workspace_id.value_or("");
    v.time_zone = utf::utf8ToWide(r.timing.time_zone);
    v.local_time = r.timing.local_time;
    v.weekdays = r.timing.weekdays;
    v.cron_expression = r.timing.cron_expression;
    v.rrule_text = r.timing.rrule_text;
    v.after_seconds = r.timing.after_seconds;
    v.every_seconds = r.timing.every_seconds;
    v.created_at_iso = r.created_at_iso;
    v.updated_at_iso = r.updated_at_iso;
    v.execution_active = r.execution_active;
    v.delivery_floor_ends_at_ms = r.delivery_floor_ends_at_ms;
    v.earlier_records_unavailable = r.earlier_records_unavailable;
    v.earlier_records_pruned = r.earlier_records_pruned;
    v.retention_days = limits.delivery_history_days;
    v.retention_records = limits.delivery_history_records;

    if (r.timing.kind == agent::ScheduleRuleKind::Daily ||
        r.timing.kind == agent::ScheduleRuleKind::Weekly) {
      v.rule_detail = utf::utf8ToWide(r.timing.local_time.substr(0, 8));
    } else if (r.timing.kind == agent::ScheduleRuleKind::Cron) {
      v.rule_detail = utf::utf8ToWide(r.timing.cron_expression);
    } else if (r.timing.kind == agent::ScheduleRuleKind::RRule) {
      v.rule_detail = utf::utf8ToWide(r.timing.rrule_text);
    }
    v.status = utf::utf8ToWide(r.status);
    // 列表视图仅需最新一条投递记录（用于关联会话跳转），完整历史由详情页按需游标分页拉取
    if (!r.delivery_history.empty()) {
      const auto& dh = r.delivery_history.back();
      v.delivery_history.push_back({
          utf::utf8ToWide(dh.scheduled_at),
          utf::utf8ToWide(dh.delivered_at),
          dh.message_id,
          dh.target_session_id,
          utf::utf8ToWide(dh.prompt),
      });
    }

    // 仅 active 且目标直接指向具体会话（非 new）的任务点亮会话时钟徽标
    if (r.raw_status == "active" && r.target.kind != "new" && !v.session_id.empty()) {
      active_sched_sessions.insert(v.session_id);
    }

    // 同步右侧已打开任务页签的标题
    const std::wstring tab_title = !v.title.empty() ? v.title : v.prompt;
    if (!tab_title.empty()) {
      dock_state_.updateScheduleTaskTabTitle(v.id, tab_title);
    }
    scheduled_items_view_.push_back(std::move(v));
  }
  if (!active_sched_sessions.empty()) {
    for (auto& s : sessions_) {
      if (active_sched_sessions.contains(s.id)) s.has_schedule = true;
    }
  }

  // 若当前选中的任务已被删除，自动清空选中态
  if (!selected_schedule_id_.empty() && findScheduledItem(selected_schedule_id_) == nullptr) {
    selected_schedule_id_.clear();
  }
}

void AppController::setSelectedScheduleId(std::string task_id) {
  selected_schedule_id_ = std::move(task_id);
  if (!selected_schedule_id_.empty()) {
    schedule_manual_create_open_ = false;
  }
  notifyUiChanged();
}

void AppController::setScheduleManualCreateOpen(bool open) {
  schedule_manual_create_open_ = open;
  if (open) {
    selected_schedule_id_.clear();
  }
  notifyUiChanged();
}

void AppController::openScheduleDetail(const std::string& task_id) {
  if (task_id.empty()) return;
  ++navigation_intent_seq_;
  active_page_ = MainPage::Schedules;
  schedule_manual_create_open_ = false;
  selected_schedule_id_ = task_id;
  // 若目标任务状态与当前筛选胶囊不匹配，自动切至对应分组保证左侧列表同步高亮
  if (const auto* item = findScheduledItem(task_id)) {
    const bool match_active = (schedule_filter_status_ == L"active" && !item->paused && !item->finished);
    const bool match_paused = (schedule_filter_status_ == L"paused" && item->paused && !item->finished);
    const bool match_done = (schedule_filter_status_ == L"done" && item->finished);
    if (schedule_filter_status_ != L"all" && !match_active && !match_paused && !match_done) {
      if (item->finished) schedule_filter_status_ = L"done";
      else if (item->paused) schedule_filter_status_ = L"paused";
      else schedule_filter_status_ = L"active";
    }
  }
  notifyUiChanged();
}

void AppController::openScheduleCreateInline() {
  ++navigation_intent_seq_;
  active_page_ = MainPage::Schedules;
  selected_schedule_id_.clear();
  schedule_manual_create_open_ = true;
  if (schedule_draft_store_) {
    schedule_draft_store_->erase("new");
  }
  notifyUiChanged();
}

void AppController::startNewSessionWithPrompt(std::wstring prompt, bool append) {
  createNewSession();
  if (append && !composer_draft_.empty()) {
    composer_draft_ += L"\n" + prompt;
  } else {
    composer_draft_ = std::move(prompt);
  }
  requestFocusComposer();
  notifyUiChanged();
}

const ScheduledItemView* AppController::findScheduledItem(std::string_view task_id) const noexcept {
  for (const auto& t : scheduled_items_view_) {
    if (t.id == task_id) return &t;
  }
  return nullptr;
}

std::vector<const ScheduledItemView*> AppController::activeSchedulesForSession(
    std::string_view session_id) const {
  std::vector<const ScheduledItemView*> out;
  if (session_id.empty()) return out;
  for (const auto& t : scheduled_items_view_) {
    if (!t.paused && !t.finished && t.target_kind != "new" && t.session_id == session_id) {
      out.push_back(&t);
    }
  }
  return out;
}

agent::ScheduleDeliveryLimits AppController::scheduleDeliveryLimits() const noexcept {
  if (!schedule_service_) return {};
  return schedule_service_->deliveryLimits();
}

void AppController::rememberScheduleTimeZone(std::string tz) {
  if (tz.empty()) return;
  recent_schedule_tzs_.erase(
      std::remove(recent_schedule_tzs_.begin(), recent_schedule_tzs_.end(), tz),
      recent_schedule_tzs_.end());
  recent_schedule_tzs_.insert(recent_schedule_tzs_.begin(), std::move(tz));
  if (recent_schedule_tzs_.size() > 5u) recent_schedule_tzs_.resize(5u);
}

ScheduleDraftStore& AppController::scheduleDraftStore() {
  if (!schedule_draft_store_) {
    schedule_draft_store_ = std::make_shared<ScheduleDraftStore>();
  }
  return *schedule_draft_store_;
}

Result<agent::ScheduleRecord> AppController::createScheduleDirect(std::string title,
                                                                  std::string prompt,
                                                                  nlohmann::json timing_spec,
                                                                  agent::ScheduleTargetSpec target) {
  if (!schedule_service_) {
    return Error{ErrorDomain::Internal, "schedule_unavailable", "Schedule service is not ready"};
  }
  auto res = schedule_service_->createTyped(std::move(title), std::move(prompt),
                                            timing_spec, target, active_session_id_);
  if (!res) return res;
  syncScheduledItemsFromService();
  schedule_manual_create_open_ = false;
  selected_schedule_id_ = res.value().id;
  if (schedule_draft_store_) {
    schedule_draft_store_->erase("new");
  }
  showSidebarToast(std::wstring(tr(L"自动化任务已创建", L"Automation created")), ToastTone::Success);
  notifyUiChanged();
  return res;
}

Result<agent::ScheduleRecord> AppController::editScheduledTask(
    const std::string& task_id,
    const agent::ScheduleService::EditPatch& patch,
    std::optional<std::string> expected_updated_at) {
  if (!schedule_service_) {
    return Error{ErrorDomain::Internal, "schedule_unavailable", "Schedule service is not ready"};
  }
  agent::ScheduleService::EditPatch eff = patch;
  if (expected_updated_at.has_value() && !expected_updated_at->empty()) {
    eff.expected_updated_at = std::move(expected_updated_at);
  }
  auto res = schedule_service_->edit(task_id, eff);
  syncScheduledItemsFromService();
  if (!res) {
    notifyUiChanged();
    return res.error();
  }
  if (eff.remove) {
    (void)dock_state_.closeScheduleTaskTab(task_id);
    if (selected_schedule_id_ == task_id) selected_schedule_id_.clear();
    if (schedule_draft_store_) schedule_draft_store_->erase(task_id);
    notifyUiChanged();
    return agent::ScheduleRecord{};
  }
  notifyUiChanged();
  if (!res.value().has_value()) {
    return Error{ErrorDomain::Internal, "schedule_not_found", "Scheduled task not found"};
  }
  return *res.value();
}

void AppController::runScheduledTaskNow(
    const std::string& task_id,
    std::function<void(bool ok, std::string code, std::string message)> on_done) {
  if (update_install_locked_ || task_id.empty() || !schedule_service_) {
    if (on_done) on_done(false, "schedule_unavailable", "Schedule service is unavailable");
    return;
  }
  auto self = shared_from_this();
  pool_.post([self, task_id, on_done = std::move(on_done)]() mutable {
    auto res = self->schedule_service_->runNow(task_id);
    const bool ok = static_cast<bool>(res);
    const std::string code = ok ? std::string{} : res.error().code;
    const std::string msg = ok ? std::string{} : res.error().message;
    self->postUi([self, ok, code, msg, on_done = std::move(on_done)]() mutable {
      self->syncScheduledItemsFromService();
      if (ok) {
        self->showSidebarToast(std::wstring(self->tr(L"已触发自动化任务立即执行", L"Automation triggered")),
                               ToastTone::Success);
      } else if (code == "schedule_execution_pending") {
        self->showSidebarToast(std::wstring(self->tr(L"任务正在运行或处于冷却间隔内，暂不可立即执行",
                                                     L"Task is running or within cooldown interval")),
                               ToastTone::Warning);
      } else if (code == "target_session_archived") {
        self->showSidebarToast(std::wstring(self->tr(L"目标会话已归档，请先取消归档或更换目标会话",
                                                     L"Target session is archived. Unarchive or change target.")),
                               ToastTone::Warning);
      } else if (code == "workspace/not-found") {
        self->showSidebarToast(std::wstring(self->tr(L"目标工作区已删除，请更换目标工作区后再执行",
                                                     L"The target workspace was deleted. Choose another workspace.")),
                               ToastTone::Warning);
      } else {
        self->showSidebarToast(
            std::wstring(self->tr(L"触发失败：", L"Run failed: ")) + utf::utf8ToWide(msg.empty() ? code : msg),
            ToastTone::Warning);
      }
      if (on_done) on_done(ok, code, msg);
    }, el::PostScope::Recompose);
  });
}

void AppController::togglePauseScheduledTask(const std::string& task_id) {
  if (!schedule_service_) return;
  if (auto cur = schedule_service_->view(task_id)) {
    agent::ScheduleService::EditPatch p;
    p.paused = !cur->paused;
    auto res = schedule_service_->edit(task_id, p);
    syncScheduledItemsFromService();
    if (!res) {
      showSidebarToast(utf::utf8ToWide(res.error().message), ToastTone::Warning);
    }
  }
  notifyUiChanged();
}

bool AppController::deleteScheduledTask(const std::string& task_id) {
  if (!schedule_service_ || task_id.empty()) return false;
  agent::ScheduleService::EditPatch p;
  p.remove = true;
  auto res = schedule_service_->edit(task_id, p);
  syncScheduledItemsFromService();
  if (!res) {
    showSidebarToast(utf::utf8ToWide(res.error().message), ToastTone::Warning);
    notifyUiChanged();
    return false;
  }
  (void)dock_state_.closeScheduleTaskTab(task_id);
  if (selected_schedule_id_ == task_id) selected_schedule_id_.clear();
  if (schedule_draft_store_) schedule_draft_store_->erase(task_id);
  showSidebarToast(std::wstring(tr(L"自动化任务已删除", L"Automation deleted")), ToastTone::Neutral);
  notifyUiChanged();
  return true;
}

int AppController::clearEndedScheduledTasks() {
  if (!schedule_service_) return 0;
  std::vector<std::string> ended_ids;
  for (const auto& t : scheduled_items_view_) {
    if (t.finished) ended_ids.push_back(t.id);
  }
  const int count = schedule_service_->deleteInactive();
  for (const auto& id : ended_ids) {
    (void)dock_state_.closeScheduleTaskTab(id);
    if (selected_schedule_id_ == id) selected_schedule_id_.clear();
    if (schedule_draft_store_) schedule_draft_store_->erase(id);
  }
  syncScheduledItemsFromService();
  if (count > 0) {
    const std::wstring msg =
        isEnglish() ? (L"Cleared " + std::to_wstring(count) + (count == 1 ? L" ended task" : L" ended tasks"))
                    : (L"已清除 " + std::to_wstring(count) + L" 个已结束任务");
    showSidebarToast(msg, ToastTone::Neutral);
  }
  notifyUiChanged();
  return count;
}

Result<agent::ScheduleDeliveryHistoryPage> AppController::loadScheduleDeliveryHistory(
    const std::string& task_id,
    size_t limit,
    const std::string& before_message_id) const {
  if (!schedule_service_) {
    return Error{ErrorDomain::Internal, "schedule_unavailable", "Schedule service is not ready"};
  }
  const std::optional<std::string_view> cursor =
      before_message_id.empty() ? std::nullopt : std::optional<std::string_view>(before_message_id);
  return schedule_service_->history(task_id, static_cast<int>(limit), cursor);
}

}  // namespace dsh::ui
