#include "plugin/builtins/builtin_registrars.h"
#include "plugin/builtins/timeline_reports.h"
#include "plugin/builtins/timeline_store.h"
#include "plugin/services/observability_services.h"

#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/paths.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_set>

namespace dsh::plugin {

namespace {

constexpr int64_t kMinuteMs = 60000;
constexpr int64_t kDayMs = 86400000;
constexpr int64_t kHistoryMs = 7LL * kDayMs;

constexpr const char* kDefaultTaskPrompt =
    "Use short, outcome-based titles. Break deliverables into checkable child actions. "
    "State the result or blocker in note. Use details for evidence, limits, and the effect on the goal. "
    "Explain unfamiliar names and what meaningful measurements show. Include counts only when they answer the user's question.";

constexpr const char* kDefaultSummaryPrompt =
    "Focus on what changed and why it matters to the user's goal. Lead with a concrete result or finding. "
    "Add useful evidence, consequences, and remaining gaps when the record supports them.";

bool validReportPeriods(const std::vector<int64_t>& periods) {
  if (periods.empty() || periods.size() > 5 || periods.front() > kDayMs) return false;
  int64_t prev = 0;
  for (int64_t p : periods) {
    if (p < kMinuteMs || p > kHistoryMs || p <= prev) return false;
    prev = p;
  }
  return true;
}

using namespace timeline_detail;

class TimelineServiceImpl final : public TimelineService {
public:
  TimelineServiceImpl() {
    auto init = std::make_shared<TimelineSnapshot>();
    init->task_prompt = kDefaultTaskPrompt;
    init->summary_prompt = kDefaultSummaryPrompt;
    snap_ = std::move(init);
  }

  void bindSessionManager(std::weak_ptr<agent::SessionManager> smgr) {
    std::scoped_lock lk(mu_);
    weak_smgr_ = std::move(smgr);
  }

  void updateConfig(const nlohmann::json& cfg) {
    std::function<void()> notify;
    {
      std::scoped_lock lk(mu_);
      language_ = cfg.value("language", std::string{"ui"});
      reminder_iterations_ = std::clamp(cfg.value("reminder_iterations", 24), 1, 10000);
      auto next = std::make_shared<TimelineSnapshot>(*snap_);
      next->language = language_;
      next->reminder_iterations = reminder_iterations_;
      next->progress_decimals = std::clamp(cfg.value("progress_decimals", 2), 0, 3);
      next->segmented_progress = cfg.value("segmented_progress", true);
      next->replace_todo = cfg.value("replace_todo", true);
      next->auto_open_sidebar = cfg.value("auto_open_sidebar", true);
      next->reports_enabled = cfg.value("reports_enabled", true);
      if (cfg.contains("task_prompt") && cfg["task_prompt"].is_string()) {
        next->task_prompt = cfg["task_prompt"].get<std::string>();
      } else {
        next->task_prompt = kDefaultTaskPrompt;
      }
      if (cfg.contains("summary_prompt") && cfg["summary_prompt"].is_string() &&
          !trimAscii(cfg["summary_prompt"].get<std::string>()).empty()) {
        next->summary_prompt = cfg["summary_prompt"].get<std::string>();
      } else {
        next->summary_prompt = kDefaultSummaryPrompt;
      }
      if (cfg.contains("level_prompts") && cfg["level_prompts"].is_array()) {
        next->level_prompts.clear();
        for (const auto& lp : cfg["level_prompts"]) {
          if (lp.is_string() && next->level_prompts.size() < 5) {
            next->level_prompts.push_back(lp.get<std::string>());
          }
        }
      } else {
        next->level_prompts.clear();
      }
      if (cfg.contains("report_periods_ms") && cfg["report_periods_ms"].is_array()) {
        std::vector<int64_t> parsed;
        for (const auto& pv : cfg["report_periods_ms"]) {
          if (pv.is_number_integer()) parsed.push_back(pv.get<int64_t>());
        }
        if (validReportPeriods(parsed)) next->report_periods_ms = std::move(parsed);
      } else if (cfg.contains("report_interval_ms") && cfg["report_interval_ms"].is_number_integer()) {
        const int64_t base = std::clamp<int64_t>(cfg["report_interval_ms"].get<int64_t>(), kMinuteMs, kDayMs);
        std::vector<int64_t> derived = {base};
        if (base * 4 <= kHistoryMs) derived.push_back(base * 4);
        if (base * 16 <= kHistoryMs) derived.push_back(base * 16);
        if (validReportPeriods(derived)) next->report_periods_ms = std::move(derived);
      } else {
        next->report_periods_ms = {900000, 3600000, 14400000};
      }
      snap_ = std::move(next);
      notify = ui_notify_;
    }
    if (notify) notify();
  }

  std::string language() const { std::scoped_lock lk(mu_); return language_; }
  bool replaceTodo() const { std::scoped_lock lk(mu_); return snap_->replace_todo; }
  std::string taskPrompt() const { std::scoped_lock lk(mu_); return snap_->task_prompt; }

  bool tickStepShouldRemind(std::string_view sid) {
    std::scoped_lock lk(mu_);
    auto it = snap_->by_session.find(std::string(sid));
    if (it == snap_->by_session.end() || it->second.tasks.empty() || it->second.overall_percent >= 100) return false;
    int& cnt = steps_without_update_[std::string(sid)];
    if (++cnt >= reminder_iterations_) { cnt = 0; return true; }
    return false;
  }

  std::shared_ptr<const TimelineSnapshot> snapshot() const override {
    std::scoped_lock lk(mu_);
    return snap_;
  }
  void setUiNotify(std::function<void()> cb) override {
    std::scoped_lock lk(mu_);
    ui_notify_ = std::move(cb);
  }
  void setFirstTreeNotify(std::function<void(std::string)> cb) override {
    std::scoped_lock lk(mu_);
    first_tree_notify_ = std::move(cb);
  }
  void setSessionDisposedNotify(std::function<void(std::string)> cb) override {
    std::scoped_lock lk(mu_);
    session_disposed_notify_ = std::move(cb);
  }

  void markSessionHasTurn(std::string_view session_id) {
    if (session_id.empty()) return;
    // 冷会话首次触发 turn/start 前先从活跃日志完整水合历史树/汇报，避免空壳占位破坏后续水合与 covered 统计
    ensureHydratedFromLive(session_id);
    std::scoped_lock lk(mu_);
    const std::string sid(session_id);
    auto it = snap_->by_session.find(sid);
    if (it != snap_->by_session.end() && it->second.has_turn) return;
    auto next = std::make_shared<TimelineSnapshot>(*snap_);
    auto& view = next->by_session[sid];
    view.session_id = sid;
    view.has_turn = true;
    snap_ = std::move(next);
  }

  void applyRecordMut(SessionTimelineView& view, std::string_view etype, const nlohmann::json& data, int64_t ts_ms) {
    applyTimelineRecord(view, etype, data, ts_ms);
  }

  void applyLiveEvent(std::string_view session_id, std::string_view etype, const nlohmann::json& data, int64_t ts_ms = 0) {
    if (session_id.empty()) return;
    std::function<void()> notify;
    std::function<void(std::string)> first_tree_cb;
    const std::string sid(session_id);
    {
      std::scoped_lock lk(mu_);
      auto next = std::make_shared<TimelineSnapshot>(*snap_);
      auto& view = next->by_session[sid];
      view.session_id = sid;
      applyRecordMut(view, etype, data, ts_ms);
      const bool is_prepared_import =
          (etype == "plugin:timeline:import" || etype == "plugin:timeline/import") &&
          data.is_object() && data.value("prepared", false);
      const bool updated_tasks =
          etype == "plugin:timeline:tasks" || etype == "plugin:timeline/tasks" ||
          ((etype == "plugin:timeline:import" || etype == "plugin:timeline/import") && !is_prepared_import) ||
          etype == "plugin:timeline:import-ready" || etype == "plugin:timeline/import-ready" ||
          ((etype == "plugin:timeline:tree" || etype == "plugin:timeline/tree") &&
           data.is_object() &&
           ((data.contains("tree") && data["tree"].is_object() &&
             data["tree"].contains("tasks") && data["tree"]["tasks"].is_array() && !data["tree"]["tasks"].empty()) ||
            (data.contains("tasks") && data["tasks"].is_array() && !data["tasks"].empty())));
      if (updated_tasks) {
        steps_without_update_[sid] = 0;
      }
      if (!view.trees.empty() && ever_had_tree_.insert(sid).second) {
        first_tree_cb = first_tree_notify_;
      }
      snap_ = std::move(next);
      notify = ui_notify_;
    }
    if (notify) notify();
    if (first_tree_cb) first_tree_cb(sid);
  }

  // 优先落盘并经 AgentLoop 同步事件总线驱动 applyLiveEvent（避免双次应用与重复 UI 通知）；无活跃会话时回退直接更新视图
  void persistOrApply(std::string_view session_id,
                      const std::string& sub_event,
                      const nlohmann::json& payload,
                      int64_t ts_ms) {
    std::shared_ptr<agent::SessionManager> smgr;
    { std::scoped_lock lk(mu_); smgr = weak_smgr_.lock(); }
    if (smgr) {
      if (auto live = smgr->findLiveSession(std::string(session_id))) {
        if (live->appendPluginEvent("timeline", sub_event, payload)) {
          return;
        }
      }
    }
    applyLiveEvent(session_id, "plugin:timeline/" + sub_event, payload, ts_ms);
  }

  void selectTree(std::string_view session_id, std::string_view tree_id) override {
    if (session_id.empty() || tree_id.empty()) return;
    const int64_t now_ts = nowEpochMs();
    nlohmann::json payload = {
        {"version", 1},
        {"sessionId", std::string(session_id)},
        {"callId", "ui-select-" + std::to_string(now_ts)},
        {"treeId", utf::capUtf8Prefix(trimAscii(tree_id), 80)},
    };
    persistOrApply(session_id, "select", payload, now_ts);
  }

  bool setTaskPriority(std::string_view session_id,
                       std::string_view tree_id,
                       std::string_view task_id,
                       std::string_view priority) override {
    if (session_id.empty() || tree_id.empty() || task_id.empty()) return false;
    std::string before_own, before_eff;
    {
      const auto pre = snapshot();
      if (auto sit = pre->by_session.find(std::string(session_id)); sit != pre->by_session.end()) {
        for (const auto& tr : sit->second.trees) {
          if (tr.id != tree_id) continue;
          for (const auto& t : tr.tasks) {
            if (t.id == task_id) {
              before_own = t.priority;
              before_eff = t.effective_priority;
              break;
            }
          }
          break;
        }
      }
    }
    const std::string clean_prio =
        (priority == "P0" || priority == "P1" || priority == "P2" || priority == "P3") ? std::string(priority) : std::string{};
    if (before_own == clean_prio) return false;

    const int64_t now_ts = nowEpochMs();
    nlohmann::json payload = {
        {"version", 1},
        {"sessionId", std::string(session_id)},
        {"treeId", utf::capUtf8Prefix(trimAscii(tree_id), 80)},
        {"taskId", utf::capUtf8Prefix(trimAscii(task_id), 80)},
        {"priority", clean_prio.empty() ? nlohmann::json(nullptr) : nlohmann::json(clean_prio)},
        {"createdAt", now_ts},
    };
    persistOrApply(session_id, "priority", payload, now_ts);

    // 检测是否进入或离开 P0 紧急优先级；若是则向正在运行的智能体注入提示（对齐原版 reminders.ts）
    std::string after_eff;
    nlohmann::json prios_j = nlohmann::json::array();
    {
      const auto post = snapshot();
      if (auto sit = post->by_session.find(std::string(session_id)); sit != post->by_session.end()) {
        for (const auto& tr : sit->second.trees) {
          for (const auto& t : tr.tasks) {
            if (tr.id == tree_id && t.id == task_id) after_eff = t.effective_priority;
            if (t.status != "retired" && t.status != "done" && !t.effective_priority.empty() && prios_j.size() < 20) {
              prios_j.push_back({{"tree", tr.id}, {"task", t.id}, {"title", t.title}, {"priority", t.effective_priority}});
            }
          }
        }
      }
    }
    const bool p0_changed = (clean_prio == "P0") || (before_own == "P0") || ((before_eff == "P0") != (after_eff == "P0"));
    if (p0_changed) {
      std::shared_ptr<agent::SessionManager> smgr;
      std::string lang;
      { std::scoped_lock lk(mu_); smgr = weak_smgr_.lock(); lang = language_; }
      if (smgr) {
        if (auto live = smgr->findLiveSession(std::string(session_id));
            live && live->status() == agent::AgentStatus::Running) {
          const std::string summary = lang.starts_with("en") ? "Timeline priority changed" : "时间线优先级已更改";
          const std::string notice =
              "Timeline priority update: P0 changed. At the next safe checkpoint, prefer the highest-priority eligible work within the current goal.\n"
              "Eligible prioritized tasks: " + prios_j.dump();
          (void)live->enqueueMessageWithSource(
              notice,
              {{"kind", "timeline-priority"}, {"form", "notice"}, {"summary", summary}},
              agent::InboxTarget::Inject);
        }
      }
    }
    return p0_changed;
  }

  std::string addAnnotation(std::string_view session_id,
                            std::string_view target_kind,
                            std::string_view tree_id,
                            std::string_view target_id,
                            std::string_view text,
                            std::string_view explicit_id) override {
    if (session_id.empty() || text.empty()) return {};
    const std::string trimmed_explicit = trimAscii(explicit_id);
    const std::string id = isValidAnnotationId(trimmed_explicit)
                               ? trimmed_explicit
                               : ("note-" + crypto::sha256Hex(std::to_string(nowEpochMs()) + std::string(text) + crypto::randomUuidV4()).substr(0, 16));
    // 幂等保护：同一 ID 重试时直接返回已保存记录
    {
      const auto cur = snapshot();
      if (auto sit = cur->by_session.find(std::string(session_id)); sit != cur->by_session.end()) {
        for (const auto& ex : sit->second.annotations) {
          if (ex.id == id) return ex.id;
        }
      }
    }
    const int64_t now_ts = nowEpochMs();
    const std::string clean_tree = utf::capUtf8Prefix(trimAscii(tree_id), 80);
    const std::string clean_target = utf::capUtf8Prefix(trimAscii(target_id), 80);
    nlohmann::json target = nlohmann::json::object();
    if (target_kind == "task") {
      if (clean_tree.empty() || clean_target.empty()) return {};
      target = {{"kind", "task"}, {"tree", clean_tree}, {"task", clean_target}};
    } else if (target_kind == "report") {
      if (clean_target.empty()) return {};
      target = {{"kind", "report"}, {"report", clean_target}};
    } else {
      if (clean_tree.empty()) return {};
      target = {{"kind", "tree"}, {"tree", clean_tree}};
    }
    const std::string clean_text = utf::capUtf8Prefix(trimAscii(text), 4000);
    if (clean_text.empty()) return {};
    nlohmann::json ann = {
        {"id", id},
        {"target", std::move(target)},
        {"text", clean_text},
        {"createdAt", now_ts},
        {"reply", nullptr},
    };
    nlohmann::json payload = {
        {"version", 1},
        {"sessionId", std::string(session_id)},
        {"annotation", std::move(ann)},
    };
    persistOrApply(session_id, "annotation", payload, now_ts);
    return id;
  }

  TimelineControlResult addControlRequest(std::string_view session_id,
                                          std::string_view target_kind,
                                          std::string_view tree_id,
                                          std::string_view task_id,
                                          std::string_view action,
                                          std::string_view text,
                                          std::string_view explicit_id) override {
    TimelineControlResult res;
    const std::string clean_tree = utf::capUtf8Prefix(trimAscii(tree_id), 80);
    const std::string clean_task = utf::capUtf8Prefix(trimAscii(task_id), 80);
    if (session_id.empty() || clean_tree.empty() || (action != "pause" && action != "resume") ||
        (target_kind == "task" && clean_task.empty())) {
      res.error = "Invalid control request";
      return res;
    }
    const int64_t now_ts = nowEpochMs();
    const std::string eff_tid = (target_kind == "task") ? clean_task : clean_tree;
    const std::string trimmed_explicit = trimAscii(explicit_id);
    const std::string id = isValidAnnotationId(trimmed_explicit)
                               ? trimmed_explicit
                               : ("note-" + crypto::sha256Hex(std::to_string(now_ts) + std::string(action) + crypto::randomUuidV4()).substr(0, 16));

    // 2 分钟同分支防重与幂等检查（对齐原版 storage.ts control()）
    {
      const auto cur = snapshot();
      if (auto sit = cur->by_session.find(std::string(session_id)); sit != cur->by_session.end()) {
        for (const auto& ex : sit->second.annotations) {
          if (ex.id == id) {
            res.annotation = ex;
            res.should_dispatch = false;
            return res;
          }
        }
        if (const auto* pending = findPendingControl(sit->second.annotations, target_kind, tree_id, eff_tid,
                                                     sit->second.trees, now_ts)) {
          res.annotation = *pending;
          res.should_dispatch = false;
          return res;
        }
      }
    }

    nlohmann::json target = (target_kind == "task")
                                ? nlohmann::json{{"kind", "task"}, {"tree", clean_tree}, {"task", eff_tid}}
                                : nlohmann::json{{"kind", "tree"}, {"tree", clean_tree}};
    const std::string clean_text = utf::capUtf8Prefix(trimAscii(text), 4000);
    nlohmann::json ann = {
        {"id", id},
        {"target", std::move(target)},
        {"text", clean_text.empty() ? std::string(action) : clean_text},
        {"createdAt", now_ts},
        {"reply", nullptr},
        {"control", {{"action", std::string(action)}, {"delivery", "sending"}, {"outcome", nullptr}}},
    };
    nlohmann::json payload = {
        {"version", 1},
        {"sessionId", std::string(session_id)},
        {"annotation", std::move(ann)},
    };
    persistOrApply(session_id, "annotation", payload, now_ts);

    // 读取经对账后的真实记录；若计划态已满足目标状态则无需再次派发消息
    const auto post = snapshot();
    if (auto sit = post->by_session.find(std::string(session_id)); sit != post->by_session.end()) {
      for (const auto& ex : sit->second.annotations) {
        if (ex.id == id) {
          res.annotation = ex;
          res.should_dispatch = ex.control_outcome.empty();
          return res;
        }
      }
    }
    res.error = "Control request was not saved";
    return res;
  }

  void recordControlDelivery(std::string_view session_id,
                             std::string_view annotation_id,
                             std::string_view delivery) override {
    const std::string clean_aid = trimAscii(annotation_id);
    if (session_id.empty() || !isValidAnnotationId(clean_aid) || (delivery != "accepted" && delivery != "unknown")) return;
    nlohmann::json payload = {
        {"version", 1},
        {"sessionId", std::string(session_id)},
        {"id", clean_aid},
        {"delivery", std::string(delivery)},
    };
    persistOrApply(session_id, "delivery", payload, nowEpochMs());
  }

  TimelineImportResult importTreeJson(std::string_view session_id,
                                      std::string_view json_content,
                                      bool copy_as_new,
                                      bool continue_work) override {
    TimelineImportResult res;
    if (session_id.empty()) { res.error = "Invalid session"; return res; }
    const int64_t now_ts = nowEpochMs();
    auto prep = prepareCheckpointImport(session_id, json_content, copy_as_new, now_ts);
    if (!prep.ok) { res.error = std::move(prep.error); return res; }

    res.resume_task_ids = std::move(prep.resume_task_ids);
    bool exists = false;
    {
      const auto cur = snapshot();
      if (auto sit = cur->by_session.find(std::string(session_id)); sit != cur->by_session.end()) {
        for (const auto& tr : sit->second.trees) {
          if (tr.id == prep.tree_id) { exists = true; break; }
        }
        if (!exists && sit->second.trees.size() >= 30) {
          res.error = "At most 30 task trees; remove an unused tree first";
          return res;
        }
      }
    }

    res.tree_id = prep.tree_id;
    if (exists) {
      res.reused = true;
      selectTree(session_id, prep.tree_id);
    } else {
      persistOrApply(session_id, "import", prep.import_payload, now_ts);
    }

    if (continue_work) {
      std::string resume_joined;
      for (size_t i = 0; i < res.resume_task_ids.size(); ++i) {
        if (i > 0) resume_joined += ", ";
        resume_joined += res.resume_task_ids[i];
      }
      res.continuation_prompt =
          "Continue task tree " + nlohmann::json(prep.title).dump() + " (" + prep.tree_id +
          ") from its saved progress. Tasks active at the checkpoint: " +
          (resume_joined.empty() ? "none" : resume_joined) +
          ". Preserve other user pauses and recheck blockers.";
    }
    return res;
  }

  std::string exportTreeJson(std::string_view session_id, std::string_view tree_id) const override {
    const auto snap = snapshot();
    auto it = snap->by_session.find(std::string(session_id));
    if (it == snap->by_session.end()) return {};
    for (const auto& tr : it->second.trees) {
      if (tr.id == tree_id) return formatCheckpointExport(it->second, tr, nowEpochMs());
    }
    return {};
  }

  TimelineRemoveResult removeTree(std::string_view session_id,
                                  std::string_view tree_id,
                                  bool draft_only) override {
    TimelineRemoveResult res;
    if (session_id.empty() || tree_id.empty()) {
      res.error = "Invalid remove target";
      return res;
    }
    std::string title;
    bool has_turn = false;
    bool found = false;
    {
      const auto cur = snapshot();
      if (auto sit = cur->by_session.find(std::string(session_id)); sit != cur->by_session.end()) {
        has_turn = sit->second.has_turn;
        for (const auto& tr : sit->second.trees) {
          if (tr.id == tree_id) { found = true; title = tr.title; break; }
        }
      }
    }
    if (draft_only && has_turn) {
      res.error = "This conversation has started. Remove the task tree from its menu instead.";
      return res;
    }
    if (!found) return res;

    nlohmann::json payload = {
        {"version", 1},
        {"sessionId", std::string(session_id)},
        {"treeId", utf::capUtf8Prefix(trimAscii(tree_id), 80)},
    };
    persistOrApply(session_id, "remove", payload, nowEpochMs());

    res.removed = true;
    res.draft = !has_turn;
    if (!res.draft) {
      res.notification_prompt =
          "User removed task tree " + nlohmann::json(title).dump() + " (" + std::string(tree_id) +
          ") from this session. Leave it removed unless the user requests it again.";
    }
    return res;
  }

  void restoreSessionRecords(std::string_view session_id,
                             const std::vector<std::pair<std::string, nlohmann::json>>& records,
                             bool has_turn) override {
    if (session_id.empty()) return;
    SessionTimelineView rebuilt;
    rebuilt.session_id = std::string(session_id);
    rebuilt.has_turn = has_turn;
    bool saw_any = false;
    for (const auto& [etype, data] : records) {
      if (etype.starts_with("plugin:timeline") || etype == "session/end-seed") {
        if (etype.starts_with("plugin:timeline")) saw_any = true;
        applyRecordMut(rebuilt, etype, data, data.is_object() ? data.value("timestampMs", int64_t{0}) : 0);
      }
    }
    std::function<void()> notify;
    {
      std::scoped_lock lk(mu_);
      const std::string sid(session_id);
      hydrated_sessions_.insert(sid);
      if (!rebuilt.trees.empty()) ever_had_tree_.insert(sid);
      auto next = std::make_shared<TimelineSnapshot>(*snap_);
      if (saw_any || has_turn) next->by_session[sid] = std::move(rebuilt);
      else next->by_session.erase(sid);
      snap_ = std::move(next);
      notify = ui_notify_;
    }
    if (notify) notify();
  }

  // 冷会话续跑（如 headless --session-id / 桌面重启后直接续聊）时从活跃会话日志惰性恢复时间线状态
  void ensureHydratedFromLive(std::string_view session_id) {
    if (session_id.empty()) return;
    const std::string sid(session_id);
    std::shared_ptr<agent::SessionManager> smgr;
    {
      std::scoped_lock lk(mu_);
      if (hydrated_sessions_.contains(sid)) return;
      smgr = weak_smgr_.lock();
    }
    if (!smgr) return;
    auto live = smgr->findLiveSession(sid);
    if (!live) return;
    SessionTimelineView rebuilt;
    rebuilt.session_id = sid;
    bool saw_any = false;
    live->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      for (const auto& ev : evs) {
        if (ev.type == "turn/start") rebuilt.has_turn = true;
        if (ev.type.starts_with("plugin:timeline") || ev.type == "session/end-seed") {
          if (ev.type.starts_with("plugin:timeline")) saw_any = true;
          applyRecordMut(rebuilt, ev.type, ev.data, ev.time_ms);
        }
      }
    });
    std::function<void()> notify;
    {
      std::scoped_lock lk(mu_);
      if (!hydrated_sessions_.contains(sid)) {
        hydrated_sessions_.insert(sid);
        if (saw_any || rebuilt.has_turn) {
          if (auto cur_it = snap_->by_session.find(sid); cur_it != snap_->by_session.end() && cur_it->second.has_turn) {
            rebuilt.has_turn = true;
          }
          if (!rebuilt.trees.empty()) ever_had_tree_.insert(sid);
          auto next = std::make_shared<TimelineSnapshot>(*snap_);
          next->by_session[sid] = std::move(rebuilt);
          snap_ = std::move(next);
          notify = ui_notify_;
        }
      }
    }
    if (notify) notify();
  }

  // 构建轮首运行时状态快照（对齐原版 guidance.ts timeline:state），同一轮内跨步复用以保护 KV Cache
  std::string buildTurnStateContext(std::string_view session_id, int turn) {
    if (session_id.empty()) return {};
    ensureHydratedFromLive(session_id);
    const std::string sid(session_id);
    std::scoped_lock lk(mu_);
    if (turn > 0) {
      if (auto cit = turn_state_cache_.find(sid); cit != turn_state_cache_.end() && cit->second.first == turn) {
        return cit->second.second;
      }
    }
    auto sit = snap_->by_session.find(sid);
    if (sit == snap_->by_session.end()) {
      if (turn > 0) turn_state_cache_[sid] = {turn, {}};
      return {};
    }
    std::string out = buildTurnStateContextPayload(sit->second);
    if (turn > 0) turn_state_cache_[sid] = {turn, out};
    return out;
  }

  void clearSessionRuntimeCache(std::string_view session_id) {
    std::function<void(std::string)> disposed_cb;
    const std::string sid(session_id);
    {
      std::scoped_lock lk(mu_);
      steps_without_update_.erase(sid);
      turn_state_cache_.erase(sid);
      ever_had_tree_.erase(sid);
      hydrated_sessions_.erase(sid);
      disposed_cb = session_disposed_notify_;
    }
    if (disposed_cb) disposed_cb(sid);
  }

private:
  mutable std::mutex mu_;
  std::shared_ptr<const TimelineSnapshot> snap_;
  std::weak_ptr<agent::SessionManager> weak_smgr_;
  std::string language_ = "ui";
  int reminder_iterations_ = 24;
  std::unordered_map<std::string, int> steps_without_update_;
  std::unordered_map<std::string, std::pair<int, std::string>> turn_state_cache_;
  std::unordered_set<std::string> ever_had_tree_;
  std::unordered_set<std::string> hydrated_sessions_;
  std::function<void()> ui_notify_;
  std::function<void(std::string)> first_tree_notify_;
  std::function<void(std::string)> session_disposed_notify_;
};

class TimelineTool final : public agent::ITool {
public:
  enum class Op : uint8_t { Tree, Tasks, Pull, Read, Reply };
  TimelineTool(std::shared_ptr<TimelineServiceImpl> svc, Op op) : svc_(std::move(svc)), op_(op) {}

  bool isMutating() const noexcept override { return op_ != Op::Pull && op_ != Op::Read; }

  llm::ToolSchema schema() const override {
    auto objSchema = [](nlohmann::json props, nlohmann::json req = nlohmann::json::array()) {
      nlohmann::json s = {{"type", "object"}, {"properties", std::move(props)}};
      if (!req.empty()) s["required"] = std::move(req);
      return s;
    };
    switch (op_) {
      case Op::Tree:
        return {"timeline_tree",
                "Start and select a new task tree, or select an existing tree for the goal. Add or edit tasks with timeline_tasks.",
                objSchema({{"action", {{"type", "string"}, {"enum", {"start", "select"}}}},
                           {"id", {{"type", "string"}}}, {"title", {{"type", "string"}}}, {"description", {{"type", "string"}}}},
                          {"action"})};
      case Op::Tasks: {
        std::string desc = "Patch tasks in one tree atomically. Groups derive status and progress from weighted leaves.";
        if (const std::string tp = svc_->taskPrompt(); !tp.empty()) desc += "\n" + tp;
        return {"timeline_tasks",
                std::move(desc),
                objSchema({{"tree", {{"type", "string"}}},
                           {"tasks", {{"type", "array"}, {"items", objSchema({
                               {"id", {{"type", "string"}}}, {"parent", {{"type", {"string", "null"}}}},
                               {"title", {{"type", "string"}}}, {"description", {{"type", "string"}}},
                               {"status", {{"type", "string"}, {"enum", {"pending", "active", "paused", "blocked", "done", "retired"}}}},
                               {"done", {{"type", "array"}, {"items", {{"type", "number"}}}}}, {"weight", {{"type", "number"}}},
                               {"note", {{"type", "string"}}}, {"details", {{"type", "string"}}}, {"subtree", {{"type", "boolean"}}}}, {"id"})}}}},
                          {"tasks"})};
      }
      case Op::Pull:
        return {"timeline_pull",
                "Check what remains before closing the current goal. Returns active or pending leaves in order, or blocked leaves.",
                objSchema({{"tree", {{"type", "string"}}}, {"limit", {{"type", "integer"}}}})};
      case Op::Read:
        return {"timeline_read",
                "Read the selected plan, its discussions, and up to three recent reports.",
                objSchema({{"tree", {{"type", "string"}}}, {"task", {{"type", "string"}}}, {"report", {{"type", "string"}}},
                           {"annotation", {{"type", "string"}}}, {"status", {{"type", "string"}}}, {"limit", {{"type", "integer"}}}})};
      case Op::Reply:
        return {"timeline_reply", "Save one reply after addressing a Timeline discussion.",
                objSchema({{"id", {{"type", "string"}}}, {"text", {{"type", "string"}}}}, {"id", "text"})};
    }
    return {};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    svc_->ensureHydratedFromLive(ctx.session_id);
    const std::string call_id = ctx.call_id.empty() ? ("call-" + std::to_string(nowEpochMs())) : ctx.call_id;
    auto emitOrApply = [&](std::string_view ev_name, const nlohmann::json& payload) {
      const std::string full = "plugin:timeline/" + std::string(ev_name);
      if (ctx.emit_session_event) ctx.emit_session_event(full, payload);
      else svc_->applyLiveEvent(ctx.session_id, full, payload, nowEpochMs());
    };

    switch (op_) {
      case Op::Tree: {
        const std::string action = args.value("action", std::string{"start"});
        if (action == "start") {
          const std::string title = trimAscii(args.value("title", std::string{}));
          if (title.empty()) return {"timeline_tree start requires non-empty title", true, std::nullopt};
          const int64_t at_ms = nowEpochMs();
          const std::string tid = "tree-" + crypto::sha256Hex(ctx.session_id + ":" + call_id + ":" + title).substr(0, 16);
          TimelineTreeView new_tree;
          new_tree.id = tid;
          new_tree.title = title;
          new_tree.description = args.value("description", std::string{});
          new_tree.created_ms = at_ms;
          new_tree.updated_ms = at_ms;
          emitOrApply("tree", {
                                  {"version", 1},
                                  {"sessionId", ctx.session_id},
                                  {"callId", call_id},
                                  {"tree", serializeTreeJson(new_tree)},
                              });
        } else {
          const std::string tid = utf::capUtf8Prefix(trimAscii(args.value("id", std::string{})), 80);
          if (tid.empty()) return {"timeline_tree select requires id", true, std::nullopt};
          bool exists = false;
          const auto pre = svc_->snapshot();
          if (auto pit = pre->by_session.find(ctx.session_id); pit != pre->by_session.end()) {
            for (const auto& tr : pit->second.trees) {
              if (tr.id == tid) { exists = true; break; }
            }
          }
          if (!exists) return {"timeline_tree select: unknown tree id '" + tid + "'", true, std::nullopt};
          emitOrApply("select", {
                                    {"version", 1},
                                    {"sessionId", ctx.session_id},
                                    {"callId", call_id},
                                    {"treeId", tid},
                                });
        }
        const auto snap = svc_->snapshot();
        nlohmann::json trees_j = nlohmann::json::array();
        std::string active_id;
        if (auto it = snap->by_session.find(ctx.session_id); it != snap->by_session.end()) {
          active_id = it->second.active_tree_id;
          for (const auto& tr : it->second.trees) trees_j.push_back({{"id", tr.id}, {"title", tr.title}});
        }
        return {nlohmann::json{{"activeTree", active_id}, {"trees", std::move(trees_j)}}.dump(), false, std::nullopt};
      }
      case Op::Tasks: {
        if (!args.contains("tasks") || !args["tasks"].is_array() || args["tasks"].empty()) {
          return {"timeline_tasks requires a non-empty tasks array", true, std::nullopt};
        }
        // 在目标树副本上应用局部 patch 并产出完整 Tree 快照，按原版规范落盘为 plugin:timeline/tree
        const int64_t at_ms = nowEpochMs();
        double before_overall = 0.0;
        int64_t prev_update_ms = 0;
        std::unordered_map<std::string, double> before_task_prog;
        TimelineTreeView working_tree;
        bool found_tree = false;
        {
          const auto pre = svc_->snapshot();
          if (auto pit = pre->by_session.find(ctx.session_id); pit != pre->by_session.end()) {
            const std::string req_tid_raw = trimAscii(llm::jsonStrOr(args, "tree"));
            const std::string req_tid = req_tid_raw.empty() ? pit->second.active_tree_id : req_tid_raw;
            for (const auto& tr : pit->second.trees) {
              if (tr.id == req_tid || (req_tid.empty() && tr.id == pit->second.active_tree_id)) {
                working_tree = tr;
                found_tree = true;
                break;
              }
            }
            if (!found_tree && !pit->second.trees.empty()) {
              working_tree = pit->second.trees.back();
              found_tree = true;
            }
          }
        }
        if (!found_tree) {
          const std::string req_tid = utf::capUtf8Prefix(trimAscii(llm::jsonStrOr(args, "tree")), 80);
          working_tree.id = req_tid.empty() ? "tree-main" : req_tid;
          working_tree.title = "Main Plan";
          working_tree.created_ms = at_ms;
          working_tree.updated_ms = at_ms;
        }
        // 预先统计有效 patch 数量，拒绝全空或无有效 id 的噪声更新
        size_t valid_patch_count = 0;
        for (const auto& pj : args["tasks"]) {
          if (pj.is_object() && !trimAscii(llm::jsonStrOr(pj, "id")).empty()) ++valid_patch_count;
        }
        if (valid_patch_count == 0) {
          return {"timeline_tasks requires at least one task object with a non-empty id", true, std::nullopt};
        }
        before_overall = working_tree.overall_progress;
        prev_update_ms = working_tree.last_task_update_ms;
        for (const auto& t : working_tree.tasks) before_task_prog[t.id] = t.progress;

        applyTaskPatchesToTree(working_tree, args["tasks"], at_ms);

        const int pct = working_tree.overall_percent;
        const double after_overall = working_tree.overall_progress;
        const std::string active_id = utf::capUtf8Prefix(trimAscii(working_tree.id), 80);
        const std::string raw_tree_title = trimAscii(working_tree.title);
        const std::string tree_title = raw_tree_title.empty() ? "Task Plan" : utf::capUtf8Prefix(raw_tree_title, 120);
        const size_t total_patched = valid_patch_count;
        nlohmann::json receipt_tasks = nlohmann::json::array();
        std::unordered_map<std::string, const TimelineTaskNode*> cur_map;
        for (const auto& t : working_tree.tasks) cur_map[t.id] = &t;
        // 计算所有被更新任务的共同父节点标题作为 receipt.branch（对齐原版 tools.ts）
        std::optional<std::string> common_parent_id;
        bool common_parent_valid = true;
        for (const auto& pj : args["tasks"]) {
          if (!pj.is_object()) continue;
          const std::string id = trimAscii(llm::jsonStrOr(pj, "id"));
          if (id.empty()) continue;
          if (auto cit = cur_map.find(id); cit != cur_map.end()) {
            const auto* tn = cit->second;
            const std::string p_id = trimAscii(tn->parent);
            if (!common_parent_id.has_value()) {
              common_parent_id = p_id;
            } else if (*common_parent_id != p_id) {
              common_parent_valid = false;
            }
            if (receipt_tasks.size() < 6) {
              const std::string clean_tid = utf::capUtf8Prefix(trimAscii(tn->id), 80);
              if (!clean_tid.empty()) {
                const std::string clean_ttitle = trimAscii(tn->title);
                const double bp = before_task_prog.contains(id) ? before_task_prog[id] : 0.0;
                receipt_tasks.push_back({
                    {"id", clean_tid},
                    {"title", clean_ttitle.empty() ? clean_tid : utf::capUtf8Prefix(clean_ttitle, 120)},
                    {"note", utf::capUtf8Prefix(tn->note, 400)},
                    {"status", normalizeStatus(tn->status)},
                    {"before", std::clamp(bp, 0.0, 1.0)},
                    {"after", std::clamp(tn->progress, 0.0, 1.0)},
                });
              }
            }
          }
        }
        if (receipt_tasks.empty()) {
          return {"timeline_tasks did not match any valid task id", true, std::nullopt};
        }
        nlohmann::json branch_val = nullptr;
        if (common_parent_valid && common_parent_id.has_value() && !common_parent_id->empty()) {
          if (auto pit = cur_map.find(*common_parent_id); pit != cur_map.end()) {
            const std::string pt = trimAscii(pit->second->title);
            if (!pt.empty()) branch_val = utf::capUtf8Prefix(pt, 120);
          }
        }
        const size_t safe_total =
            std::clamp<size_t>(std::max<size_t>(total_patched, std::max<size_t>(1, receipt_tasks.size())), 1, 1000);
        nlohmann::json receipt = {
            {"version", 1},
            {"tree", active_id.empty() ? "tree-main" : active_id},
            {"title", tree_title},
            {"branch", std::move(branch_val)},
            {"at", at_ms},
            {"previousAt", prev_update_ms > 0 ? nlohmann::json(prev_update_ms) : nlohmann::json(nullptr)},
            {"before", std::clamp(before_overall, 0.0, 1.0)},
            {"after", std::clamp(after_overall, 0.0, 1.0)},
            {"total", safe_total},
            {"tasks", receipt_tasks},
        };
        nlohmann::json tree_record = {
            {"version", 1},
            {"sessionId", ctx.session_id},
            {"callId", call_id},
            {"tree", serializeTreeJson(working_tree)},
        };
        if (!receipt_tasks.empty()) {
          tree_record["receipt"] = receipt;
        }
        emitOrApply("tree", tree_record);

        return {nlohmann::json{{"tree", active_id}, {"overallPercent", pct}, {"updated", total_patched}}.dump(),
                false, nlohmann::json{{"cardType", "timeline"}, {"timeline", std::move(receipt)}, {"tasks", args["tasks"]}}};
      }
      case Op::Pull: {
        const auto snap = svc_->snapshot();
        const int limit = std::clamp(args.value("limit", 12), 1, 100);
        auto it = snap->by_session.find(ctx.session_id);
        if (it == snap->by_session.end() || it->second.tasks.empty()) {
          return {nlohmann::json{{"tree", nullptr}, {"next", "plan"}, {"tasks", nlohmann::json::array()}}.dump(), false, std::nullopt};
        }
        const auto& view = it->second;
        int active_c = 0, pending_c = 0, blocked_c = 0, paused_c = 0, done_c = 0;
        nlohmann::json runnable = nlohmann::json::array(), blocked = nlohmann::json::array();
        for (const auto& t : view.tasks) {
          if (t.is_group || t.status == "retired") continue;
          if (t.status == "done") ++done_c;
          else if (t.status == "paused") ++paused_c;
          else if (t.status == "blocked") {
            ++blocked_c;
            if (static_cast<int>(blocked.size()) < limit) blocked.push_back({{"id", t.id}, {"title", t.title}, {"status", t.status}, {"note", t.note}});
          } else {
            if (t.status == "active") ++active_c;
            else ++pending_c;
            if (static_cast<int>(runnable.size()) < limit) {
              runnable.push_back({{"id", t.id}, {"parent", t.parent}, {"title", t.title}, {"status", t.status}, {"priority", t.priority}, {"note", t.note}});
            }
          }
        }
        const std::string next_st = !runnable.empty() ? "work" : (!blocked.empty() ? "recheck-blocked" : (paused_c > 0 ? "paused" : "done"));
        return {nlohmann::json{
                    {"tree", {{"id", view.active_tree_id}, {"title", view.active_tree_title}, {"overallPercent", view.overall_percent}}},
                    {"next", next_st},
                    {"counts", {{"active", active_c}, {"pending", pending_c}, {"blocked", blocked_c}, {"paused", paused_c}, {"done", done_c}}},
                    {"tasks", !runnable.empty() ? std::move(runnable) : std::move(blocked)}}.dump(),
                false, std::nullopt};
      }
      case Op::Read: {
        const auto snap = svc_->snapshot();
        auto it = snap->by_session.find(ctx.session_id);
        if (it == snap->by_session.end()) {
          return {nlohmann::json{{"tree", nullptr}, {"reports", nlohmann::json::array()}}.dump(), false, std::nullopt};
        }
        const auto& view = it->second;
        const std::string want_task = args.value("task", std::string{}), want_status = args.value("status", std::string{});
        nlohmann::json tasks_j = nlohmann::json::array(), reps_j = nlohmann::json::array();
        for (const auto& t : view.tasks) {
          if (!want_task.empty() && t.id != want_task) continue;
          if (!want_status.empty()) {
            if (want_status == "unfinished" && (t.status == "done" || t.status == "retired")) continue;
            if (want_status != "unfinished" && t.status != want_status) continue;
          }
          tasks_j.push_back({{"id", t.id}, {"parent", t.parent}, {"title", t.title}, {"status", t.status},
                             {"priority", t.priority}, {"progressPercent", t.progress_percent}, {"weight", t.weight},
                             {"note", t.note}, {"details", t.detail}});
        }
        for (size_t i = view.reports.size() > 3 ? (view.reports.size() - 3) : 0; i < view.reports.size(); ++i) {
          reps_j.push_back({{"id", view.reports[i].id}, {"timestampMs", view.reports[i].timestamp_ms},
                            {"summary", view.reports[i].summary}, {"highlights", view.reports[i].highlights}});
        }
        return {nlohmann::json{{"tree", {{"id", view.active_tree_id}, {"title", view.active_tree_title}, {"overallPercent", view.overall_percent}}},
                               {"tasks", std::move(tasks_j)}, {"reports", std::move(reps_j)}}.dump(),
                false, std::nullopt};
      }
      case Op::Reply: {
        const std::string aid = trimAscii(args.value("id", std::string{}));
        const std::string txt = utf::capUtf8Prefix(trimAscii(args.value("text", std::string{})), 4000);
        if (!isValidAnnotationId(aid) || txt.empty()) {
          return {"timeline_reply requires a valid annotation id and non-empty text", true, std::nullopt};
        }
        emitOrApply("reply", {
                                 {"version", 1},
                                 {"sessionId", ctx.session_id},
                                 {"id", aid},
                                 {"text", txt},
                                 {"createdAt", nowEpochMs()},
                             });
        return {nlohmann::json{{"annotation", aid}, {"resolved", true}}.dump(), false, std::nullopt};
      }
    }
    return {};
  }

private:
  std::shared_ptr<TimelineServiceImpl> svc_;
  Op op_;
};

constexpr const char* kTimelineManagerPrompt =
    "## Task planning with Timeline\n"
    "Before substantive multi-step work, reuse the goal's tree or start one with `timeline_tree`. "
    "Group work by deliverable and split large steps into checkable child tasks. "
    "Use `timeline_tasks` at meaningful checkpoints to update leaves and revise the tree as scope changes. "
    "Before a final answer on planned work, save progress and call `timeline_pull` for that goal.";

constexpr const char* kTimelineWorkerPrompt =
    "## Shared task planning\n"
    "The delegating manager owns the shared Timeline tree. At milestones, blockers, and completion, "
    "report assigned tree/task IDs, verified results, and remaining work to your parent.";

class TimelinePlugin final : public IPlugin {
public:
  Result<void> activate(PluginContext& ctx) override {
    svc_ = std::make_shared<TimelineServiceImpl>();
    svc_->bindSessionManager(ctx.sessionManagerPtr());
    svc_->updateConfig(ctx.config());
    ctx.provideService<TimelineService>(svc_);

    for (auto op : {TimelineTool::Op::Tree, TimelineTool::Op::Tasks, TimelineTool::Op::Pull,
                    TimelineTool::Op::Read, TimelineTool::Op::Reply}) {
      ctx.registerTool(std::make_shared<TimelineTool>(svc_, op));
    }

    auto svc = svc_;
    reports_ = std::make_shared<TimelineReportScheduler>(
        ctx.providersPtr(),
        ctx.sessionManagerPtr(),
        ctx.threadPool(),
        ctx.stopToken(),
        [svc]() { return svc->snapshot(); },
        [svc](std::string_view sid, const nlohmann::json& payload) {
          const int64_t ts = (payload.contains("report") && payload["report"].is_object())
                                 ? payload["report"].value("end", nowEpochMs())
                                 : payload.value("timestampMs", nowEpochMs());
          svc->persistOrApply(sid, "report", payload, ts);
        },
        [svc](std::string_view sid, std::string rep_id, std::string msg) {
          const int64_t ts = nowEpochMs();
          nlohmann::json payload = {
              {"version", 1},
              {"sessionId", std::string(sid)},
              {"id", std::move(rep_id)},
              {"message", std::move(msg)},
          };
          svc->persistOrApply(sid, "failure", payload, ts);
        });
    applyReportsConfig(ctx.config());
    reports_->start();
    auto rep_sched = reports_;
    ctx.defer([rep_sched]() { rep_sched->shutdownAndDrain(); });

    ctx.on<agent::SessionEventNotice>([svc, rep_sched](const agent::SessionEventNotice& n) {
      if (n.event.type == "turn/start" && n.session.delegation_depth == 0) {
        svc->markSessionHasTurn(n.session.session_id);
      }
      if (n.event.type.starts_with("plugin:timeline")) {
        svc->applyLiveEvent(n.session.session_id, n.event.type, n.event.data, n.event.time_ms);
      }
      rep_sched->onSessionEvent(n.session.session_id, n.session.delegation_depth, n.event);
    });

    ctx.intercept<agent::ToolPreExecuteContext>([svc](agent::ToolPreExecuteContext& pre, const std::function<void()>& next) {
      if (pre.tool_name == "todo_write" && svc->replaceTodo()) {
        pre.propose(agent::ApprovalDecision::Deny,
                    pre.delegation_depth > 0
                        ? "The delegating agent owns the shared task tree. Report progress and blockers to your parent."
                        : "Timeline replaces Todo. Use timeline_tree and timeline_tasks.");
      }
      next();
    });

    ctx.on<agent::SessionDisposedNotice>([svc, rep_sched](const agent::SessionDisposedNotice& ev) {
      svc->clearSessionRuntimeCache(ev.session_id);
      rep_sched->onSessionDisposed(ev.session_id);
    });

    ctx.intercept<agent::SessionBootstrapContext>(
        [svc](agent::SessionBootstrapContext& boot, const std::function<void()>& next) {
          const auto& sref = boot.session;
          // 1) 静态系统规划提示（timeline:planning）
          std::string body = (sref.delegation_depth > 0) ? kTimelineWorkerPrompt : kTimelineManagerPrompt;
          const std::string lang = svc->language();
          if (sref.delegation_depth == 0 && !lang.empty() && lang != "ui" && lang != "chat") {
            body += "\n\nWrite Timeline task titles, notes, and summaries in " + lang + ".";
          }
          boot.extra_items.push_back(agent::SessionBootstrapItem{
              "system-prompt",
              "timeline:planning",
              std::move(body),
              {},
              agent::SessionBootstrapItem::Target::SystemPrompt,
              450,
              false});

          // 2) 轮首运行时任务树/批注状态注入（timeline:state）
          if (sref.delegation_depth == 0) {
            std::string state_txt = svc->buildTurnStateContext(sref.session_id, boot.turn);
            if (!state_txt.empty()) {
              boot.extra_items.push_back(agent::SessionBootstrapItem{
                  "runtime-context",
                  "timeline:state",
                  std::move(state_txt),
                  {},
                  agent::SessionBootstrapItem::Target::RuntimeContext,
                  450,
                  true});
            }
          }

          // 3) 统一遮蔽 todo_write（同时对标准模式工具表与 PTC TypeScript SDK 生效）
          if (svc->replaceTodo()) {
            boot.masked_tools.insert("todo_write");
          }
          next();
        });

    ctx.intercept<agent::StepPrepareContext>([svc, rep_sched](agent::StepPrepareContext& sp, const std::function<void()>& next) {
      if (svc->replaceTodo()) {
        sp.tool_schemas.erase(std::remove_if(sp.tool_schemas.begin(), sp.tool_schemas.end(),
                                             [](const llm::ToolSchema& s) { return s.name == "todo_write"; }),
                              sp.tool_schemas.end());
      }
      if (sp.session.delegation_depth == 0) {
        rep_sched->recordModelSelection(sp.session.session_id, sp.selection);
        if (svc->tickStepShouldRemind(sp.session.session_id)) {
          sp.tail_reminders.push_back("Timeline reminder: record recent task progress or blockers with `timeline_tasks` before continuing.");
        }
      }
      next();
    });

    agent::SlashCommandSpec cmd{"timeline", {}, "查看时间线进度或从 @file.json 导入检查点",
                                "Open Timeline or import a task-tree checkpoint",
                                "/timeline [@plan.timeline.json] [--continue] [--copy]"};
    ctx.registerSlashCommand(std::move(cmd), [svc](const agent::SlashCommandInvocation& inv) -> Result<agent::SlashCommandOutcome> {
      using Kind = agent::SlashCommandOutcome::Kind;
      const std::string raw = trimAscii(inv.raw_args);
      if (raw.empty()) {
        const auto snap = svc->snapshot();
        auto it = snap->by_session.find(inv.session.session_id);
        if (it == snap->by_session.end() || it->second.tasks.empty()) {
          return agent::SlashCommandOutcome{Kind::HandledLocally, "当前会话暂无时间线记录。用法: /timeline @plan.timeline.json [--continue] [--copy]"};
        }
        return agent::SlashCommandOutcome{Kind::HandledLocally,
                                          "时间线总进度: " + std::to_string(it->second.overall_percent) + "% (" +
                                              std::to_string(it->second.tasks.size()) + " 项任务, " + std::to_string(it->second.reports.size()) + " 份阶段报告)"};
      }
      if (!raw.starts_with('@')) return Error::make(ErrorDomain::Internal, "TIMELINE_USAGE", "用法: /timeline @plan.timeline.json [--continue] [--copy]");
      std::string path_tok;
      size_t rest_off = 0;
      if (raw.size() >= 3 && raw[1] == '"') {
        const size_t qend = raw.find('"', 2);
        if (qend == std::string::npos) return Error::make(ErrorDomain::Internal, "TIMELINE_USAGE", "未闭合的引号路径");
        path_tok = raw.substr(2, qend - 2); rest_off = qend + 1;
      } else {
        const size_t sp = raw.find_first_of(" \t", 1);
        path_tok = (sp == std::string::npos) ? raw.substr(1) : raw.substr(1, sp - 1);
        rest_off = (sp == std::string::npos) ? raw.size() : sp;
      }
      bool want_continue = false, want_copy = false;
      for (std::istringstream iss(raw.substr(rest_off));;) {
        std::string flag;
        if (!(iss >> flag)) break;
        if (flag == "--continue") want_continue = true;
        else if (flag == "--copy") want_copy = true;
        else return Error::make(ErrorDomain::Internal, "TIMELINE_USAGE", "未知参数: " + flag);
      }

      std::filesystem::path fp(utf::utf8ToWide(path_tok));
      if (fp.is_relative() && !inv.session.workspace_uri.empty() && !inv.session.workspace_uri.starts_with("ssh://")) {
        fp = std::filesystem::path(utf::utf8ToWide(inv.session.workspace_uri)) / fp;
      }
      std::ifstream in(compat::toNativeLongPath(fp), std::ios::binary);
      if (!in.is_open()) return Error::make(ErrorDomain::Io, "TIMELINE_OPEN_FAILED", "无法读取检查点文件: " + path_tok);
      std::ostringstream buf; buf << in.rdbuf();
      auto imp = svc->importTreeJson(inv.session.session_id, buf.str(), want_copy, want_continue);
      if (!imp.error.empty()) return Error::make(ErrorDomain::Format, "TIMELINE_IMPORT_FAILED", imp.error);
      if (want_continue && !imp.continuation_prompt.empty()) {
        return agent::SlashCommandOutcome{Kind::SubmitPrompt, std::move(imp.continuation_prompt)};
      }
      return agent::SlashCommandOutcome{Kind::HandledLocally, "已导入时间线任务树 [" + imp.tree_id + "]"};
    });
    return Result<void>::success();
  }

  bool onConfigChanged(const nlohmann::json& new_config) override {
    if (svc_) svc_->updateConfig(new_config);
    applyReportsConfig(new_config);
    return true;
  }

private:
  void applyReportsConfig(const nlohmann::json& cfg) {
    if (!reports_ || !svc_) return;
    (void)cfg;
    const auto snap = svc_->snapshot();
    reports_->updateConfig(snap->reports_enabled, svc_->language(),
                           snap->summary_prompt, snap->report_periods_ms, snap->level_prompts);
  }

  std::shared_ptr<TimelineServiceImpl> svc_;
  std::shared_ptr<TimelineReportScheduler> reports_;
};

}  // namespace

std::unique_ptr<IPlugin> createTimelineBuiltinPlugin() {
  return std::make_unique<TimelinePlugin>();
}

}  // namespace dsh::plugin
