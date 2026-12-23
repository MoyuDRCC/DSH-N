#include "plugin/builtins/builtin_registrars.h"
#include "plugin/builtins/timeline_internal.h"
#include "plugin/builtins/timeline_reports.h"
#include "plugin/builtins/timeline_store.h"
#include "plugin/services/observability_services.h"

#include "base/crypto.h"
#include "base/log.h"
#include "base/time_utils.h"
#include "base/utf.h"

#include <algorithm>
#include <mutex>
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

bool validReportPeriods(const std::vector<int64_t>& periods) {
  if (periods.empty() || periods.size() > 5 || periods.front() > kDayMs) return false;
  int64_t prev = 0;
  for (int64_t p : periods) {
    if (p < kMinuteMs || p > kHistoryMs || p <= prev) return false;
    prev = p;
  }
  return true;
}

// 退役字段 reportReasoningEffort 只在 Timeline 插件激活时阻断；未激活时配置可原样保留。
Result<void> validateTimelineConfig(const nlohmann::json& cfg) {
  if (cfg.is_object() && cfg.contains("report_reasoning_effort")) {
    return Error::make(ErrorDomain::Format, "TIMELINE_INVALID_CONFIG",
                       "Move reportReasoningEffort to config.reasoningEffort in the auxiliary-model-timeline-report entry.");
  }
  return Result<void>::success();
}

using namespace timeline_detail;

class TimelineServiceImpl final : public TimelineToolService {
public:
  TimelineServiceImpl() {
    auto init = std::make_shared<TimelineSnapshot>();
    init->task_prompt = kDefaultTaskPrompt;
    init->summary_prompt = kDefaultSummaryPrompt;
    snap_ = std::move(init);
  }

  void bindHost(std::weak_ptr<agent::SessionManager> smgr, std::shared_ptr<compat::ConfigStore> cfg_store) {
    std::scoped_lock lk(mu_);
    weak_smgr_ = std::move(smgr);
    config_store_ = std::move(cfg_store);
  }

  void updateConfig(const nlohmann::json& cfg) {
    std::function<void()> notify;
    {
      std::scoped_lock lk(mu_);
      language_ = llm::jsonStrOr(cfg, "language", "ui");
      reminder_iterations_ = std::max(1, llm::jsonIntOr(cfg, "reminder_iterations", 24));
      auto next = std::make_shared<TimelineSnapshot>(*snap_);
      next->language = language_;
      next->reminder_iterations = reminder_iterations_;
      next->progress_decimals = std::clamp(llm::jsonIntOr(cfg, "progress_decimals", 2), 0, 3);
      next->segmented_progress = llm::jsonBoolOr(cfg, "segmented_progress", true);
      next->replace_todo = llm::jsonBoolOr(cfg, "replace_todo", true);
      next->auto_open_sidebar = llm::jsonBoolOr(cfg, "auto_open_sidebar", true);
      next->reports_enabled = llm::jsonBoolOr(cfg, "reports_enabled", true);
      next->task_prompt = (cfg.contains("task_prompt") && cfg["task_prompt"].is_string())
                              ? cfg["task_prompt"].get<std::string>() : std::string(kDefaultTaskPrompt);
      next->summary_prompt = (cfg.contains("summary_prompt") && cfg["summary_prompt"].is_string() &&
                              !trimAscii(cfg["summary_prompt"].get<std::string>()).empty())
                                 ? cfg["summary_prompt"].get<std::string>() : std::string(kDefaultSummaryPrompt);
      next->level_prompts.clear();
      if (cfg.contains("level_prompts") && cfg["level_prompts"].is_array()) {
        for (const auto& lp : cfg["level_prompts"]) {
          if (lp.is_string() && next->level_prompts.size() < 5) next->level_prompts.push_back(lp.get<std::string>());
        }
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
  std::string taskPrompt() const override { std::scoped_lock lk(mu_); return snap_->task_prompt; }

  // 解析对模型生效的目标语言（language == "ui" 时动态读取 ConfigStore 当前界面语言）
  std::string resolvedOutputLanguage() const {
    std::string lang;
    std::shared_ptr<compat::ConfigStore> store;
    { std::scoped_lock lk(mu_); lang = language_; store = config_store_; }
    return resolveTimelineOutputLanguage(lang, store.get());
  }

  // 检查指定会话是否存在活跃运行中的轮次（用于 /timeline 导入门禁）
  bool isSessionRunning(std::string_view session_id) const override {
    std::shared_ptr<agent::SessionManager> smgr;
    { std::scoped_lock lk(mu_); smgr = weak_smgr_.lock(); }
    if (!smgr) return false;
    if (auto live = smgr->findLiveSession(session_id)) {
      return live->status() != agent::AgentStatus::Idle || live->isActivelyRunning();
    }
    return false;
  }

  bool tickStepShouldRemind(std::string_view sid) {
    std::scoped_lock lk(mu_);
    auto it = snap_->by_session.find(std::string(sid));
    if (it == snap_->by_session.end() || it->second.tasks.empty() || it->second.overall_percent >= 100) return false;
    int& cnt = steps_without_update_[std::string(sid)];
    if (++cnt >= reminder_iterations_) { cnt = 0; return true; }
    return false;
  }

  std::shared_ptr<const TimelineSnapshot> snapshot() const override { std::scoped_lock lk(mu_); return snap_; }
  void setUiNotify(std::function<void()> cb) override { std::scoped_lock lk(mu_); ui_notify_ = std::move(cb); }
  void setFirstTreeNotify(std::function<void(std::string)> cb) override { std::scoped_lock lk(mu_); first_tree_notify_ = std::move(cb); }
  void setSessionDisposedNotify(std::function<void(std::string)> cb) override { std::scoped_lock lk(mu_); session_disposed_notify_ = std::move(cb); }

  void markSessionHasTurn(std::string_view session_id) {
    if (session_id.empty()) return;
    // 冷会话首次触发 turn/start 前先从活跃日志完整水合历史树/汇报，避免空壳占位破坏后续水合与 covered 统计
    ensureHydratedFromLive(session_id);
    std::scoped_lock lk(mu_);
    const std::string sid(session_id);
    if (auto it = snap_->by_session.find(sid); it != snap_->by_session.end() && it->second.has_turn) return;
    auto next = std::make_shared<TimelineSnapshot>(*snap_);
    auto& view = next->by_session[sid];
    view.session_id = sid;
    view.has_turn = true;
    snap_ = std::move(next);
  }

  void applyLiveEvent(std::string_view session_id, std::string_view etype,
                      const nlohmann::json& data, int64_t ts_ms = 0, uint64_t event_seq = 0) override {
    if (session_id.empty()) return;
    std::function<void()> notify;
    std::function<void(std::string)> first_tree_cb;
    const std::string sid(session_id);
    {
      std::scoped_lock lk(mu_);
      // 已通过日志水合覆盖的序号直接跳过，避免并发水合与实时事件双次应用
      if (event_seq > 0) {
        if (auto hit = hydrated_max_seq_.find(sid); hit != hydrated_max_seq_.end() && event_seq <= hit->second) {
          return;
        }
        hydrated_max_seq_[sid] = event_seq;
      }
      ++session_live_gen_[sid];
      auto next = std::make_shared<TimelineSnapshot>(*snap_);
      auto& view = next->by_session[sid];
      view.session_id = sid;
      applyTimelineRecord(view, etype, data, ts_ms);
      const bool is_prepared_import =
          (etype == "plugin:timeline:import" || etype == "plugin:timeline/import") &&
          llm::jsonBoolOr(data, "prepared", false);
      const bool updated_tasks =
          etype == "plugin:timeline:tasks" || etype == "plugin:timeline/tasks" ||
          ((etype == "plugin:timeline:import" || etype == "plugin:timeline/import") && !is_prepared_import) ||
          etype == "plugin:timeline:import-ready" || etype == "plugin:timeline/import-ready" ||
          ((etype == "plugin:timeline:tree" || etype == "plugin:timeline/tree") && data.is_object() &&
           ((data.contains("tree") && data["tree"].is_object() && data["tree"].contains("tasks") &&
             data["tree"]["tasks"].is_array() && !data["tree"]["tasks"].empty()) ||
            (data.contains("tasks") && data["tasks"].is_array() && !data["tasks"].empty())));
      if (updated_tasks) steps_without_update_[sid] = 0;
      if (!view.trees.empty() && ever_had_tree_.insert(sid).second) first_tree_cb = first_tree_notify_;
      snap_ = std::move(next);
      notify = ui_notify_;
    }
    if (notify) notify();
    if (first_tree_cb) first_tree_cb(sid);
  }

  // 优先落盘并经 AgentLoop 同步事件总线驱动 applyLiveEvent（避免双次应用）；无活跃会话时回退直接更新视图
  void persistOrApply(std::string_view session_id, const std::string& sub_event,
                      const nlohmann::json& payload, int64_t ts_ms) {
    std::shared_ptr<agent::SessionManager> smgr;
    { std::scoped_lock lk(mu_); smgr = weak_smgr_.lock(); }
    if (smgr) {
      if (auto live = smgr->findLiveSession(std::string(session_id))) {
        if (live->appendPluginEvent("timeline", sub_event, payload)) return;
      }
    }
    applyLiveEvent(session_id, "plugin:timeline/" + sub_event, payload, ts_ms);
  }

  void selectTree(std::string_view session_id, std::string_view tree_id) override {
    if (session_id.empty() || tree_id.empty()) return;
    const int64_t now_ts = nowEpochMs();
    persistOrApply(session_id, "select",
                   {{"version", 1}, {"sessionId", std::string(session_id)},
                    {"callId", "ui-select-" + std::to_string(now_ts)},
                    {"treeId", utf::capUtf8Prefix(trimAscii(tree_id), 80)}},
                   now_ts);
  }

  bool setTaskPriority(std::string_view session_id, std::string_view tree_id,
                       std::string_view task_id, std::string_view priority) override {
    if (session_id.empty() || tree_id.empty() || task_id.empty()) return false;
    std::string before_own, before_eff;
    if (const auto pre = snapshot(); pre->by_session.contains(std::string(session_id))) {
      for (const auto& tr : pre->by_session.at(std::string(session_id)).trees) {
        if (tr.id != tree_id) continue;
        for (const auto& t : tr.tasks) {
          if (t.id == task_id) { before_own = t.priority; before_eff = t.effective_priority; break; }
        }
        break;
      }
    }
    const std::string clean_prio =
        (priority == "P0" || priority == "P1" || priority == "P2" || priority == "P3") ? std::string(priority) : std::string{};
    if (before_own == clean_prio) return false;

    const int64_t now_ts = nowEpochMs();
    persistOrApply(session_id, "priority",
                   {{"version", 1}, {"sessionId", std::string(session_id)},
                    {"treeId", utf::capUtf8Prefix(trimAscii(tree_id), 80)},
                    {"taskId", utf::capUtf8Prefix(trimAscii(task_id), 80)},
                    {"priority", clean_prio.empty() ? nlohmann::json(nullptr) : nlohmann::json(clean_prio)},
                    {"createdAt", now_ts}},
                   now_ts);

    // 检测是否进入或离开 P0 紧急优先级；若是则向正在运行的智能体注入提醒提示
    std::string after_eff;
    nlohmann::json prios_j = nlohmann::json::array();
    if (const auto post = snapshot(); post->by_session.contains(std::string(session_id))) {
      for (const auto& tr : post->by_session.at(std::string(session_id)).trees) {
        for (const auto& t : tr.tasks) {
          if (tr.id == tree_id && t.id == task_id) after_eff = t.effective_priority;
          if (t.status != "retired" && t.status != "done" && !t.effective_priority.empty() && prios_j.size() < 20) {
            prios_j.push_back({{"tree", tr.id}, {"task", t.id}, {"title", t.title}, {"priority", t.effective_priority}});
          }
        }
      }
    }
    const bool p0_changed = (clean_prio == "P0") || (before_own == "P0") || ((before_eff == "P0") != (after_eff == "P0"));
    if (p0_changed) {
      std::shared_ptr<agent::SessionManager> smgr;
      std::shared_ptr<compat::ConfigStore> store;
      std::string lang;
      { std::scoped_lock lk(mu_); smgr = weak_smgr_.lock(); store = config_store_; lang = language_; }
      if (smgr) {
        if (auto live = smgr->findLiveSession(std::string(session_id));
            live && live->status() == agent::AgentStatus::Running) {
          std::string eff_lang = resolveTimelineOutputLanguage(lang, store.get());
          if (eff_lang.empty()) eff_lang = resolveUiLanguageFromStore(store.get());
          const std::string summary = eff_lang.starts_with("en") ? "Timeline priority changed" : "时间线优先级已更改";
          const std::string notice =
              "Timeline priority update: P0 changed. At the next safe checkpoint, prefer the highest-priority eligible work within the current goal.\n"
              "Eligible prioritized tasks: " + prios_j.dump();
          (void)live->enqueueMessageWithSource(
              notice, {{"kind", "timeline-priority"}, {"form", "notice"}, {"summary", summary}},
              agent::InboxTarget::Inject);
        }
      }
    }
    return p0_changed;
  }

  std::string addAnnotation(std::string_view session_id, std::string_view target_kind,
                            std::string_view tree_id, std::string_view target_id,
                            std::string_view text, std::string_view explicit_id) override {
    if (session_id.empty() || text.empty()) return {};
    const std::string trimmed_explicit = trimAscii(explicit_id);
    const std::string id = isValidAnnotationId(trimmed_explicit)
                               ? trimmed_explicit
                               : ("note-" + crypto::sha256Hex(std::to_string(nowEpochMs()) + std::string(text) + crypto::randomUuidV4()).substr(0, 16));
    if (const auto cur = snapshot(); cur->by_session.contains(std::string(session_id))) {
      for (const auto& ex : cur->by_session.at(std::string(session_id)).annotations) {
        if (ex.id == id) return ex.id;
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
    nlohmann::json ann = {{"id", id}, {"target", std::move(target)}, {"text", clean_text}, {"createdAt", now_ts}, {"reply", nullptr}};
    persistOrApply(session_id, "annotation",
                   {{"version", 1}, {"sessionId", std::string(session_id)}, {"annotation", std::move(ann)}}, now_ts);
    return id;
  }

  TimelineControlResult addControlRequest(std::string_view session_id, std::string_view target_kind,
                                          std::string_view tree_id, std::string_view task_id,
                                          std::string_view action, std::string_view text,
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

    // 2 分钟同分支防重与幂等控制检查
    if (const auto cur = snapshot(); cur->by_session.contains(std::string(session_id))) {
      const auto& sview = cur->by_session.at(std::string(session_id));
      for (const auto& ex : sview.annotations) {
        if (ex.id == id) { res.annotation = ex; res.should_dispatch = false; return res; }
      }
      if (const auto* pending = findPendingControl(sview.annotations, target_kind, tree_id, eff_tid, sview.trees, now_ts)) {
        res.annotation = *pending; res.should_dispatch = false; return res;
      }
    }

    nlohmann::json target = (target_kind == "task")
                                ? nlohmann::json{{"kind", "task"}, {"tree", clean_tree}, {"task", eff_tid}}
                                : nlohmann::json{{"kind", "tree"}, {"tree", clean_tree}};
    const std::string clean_text = utf::capUtf8Prefix(trimAscii(text), 4000);
    nlohmann::json ann = {
        {"id", id}, {"target", std::move(target)}, {"text", clean_text.empty() ? std::string(action) : clean_text},
        {"createdAt", now_ts}, {"reply", nullptr},
        {"control", {{"action", std::string(action)}, {"delivery", "sending"}, {"outcome", nullptr}}},
    };
    persistOrApply(session_id, "annotation",
                   {{"version", 1}, {"sessionId", std::string(session_id)}, {"annotation", std::move(ann)}}, now_ts);

    if (const auto post = snapshot(); post->by_session.contains(std::string(session_id))) {
      for (const auto& ex : post->by_session.at(std::string(session_id)).annotations) {
        if (ex.id == id) { res.annotation = ex; res.should_dispatch = ex.control_outcome.empty(); return res; }
      }
    }
    res.error = "Control request was not saved";
    return res;
  }

  void recordControlDelivery(std::string_view session_id, std::string_view annotation_id,
                             std::string_view delivery) override {
    const std::string clean_aid = trimAscii(annotation_id);
    if (session_id.empty() || !isValidAnnotationId(clean_aid) || (delivery != "accepted" && delivery != "unknown")) return;
    persistOrApply(session_id, "delivery",
                   {{"version", 1}, {"sessionId", std::string(session_id)}, {"id", clean_aid}, {"delivery", std::string(delivery)}},
                   nowEpochMs());
  }

  TimelineImportResult importTreeJson(std::string_view session_id, std::string_view json_content,
                                      bool copy_as_new, bool continue_work) override {
    TimelineImportResult res;
    if (session_id.empty()) { res.error = "Invalid session"; return res; }
    const int64_t now_ts = nowEpochMs();
    auto prep = prepareCheckpointImport(session_id, json_content, copy_as_new, now_ts);
    if (!prep.ok) { res.error = std::move(prep.error); return res; }

    res.resume_task_ids = std::move(prep.resume_task_ids);
    bool exists = false;
    if (const auto cur = snapshot(); cur->by_session.contains(std::string(session_id))) {
      const auto& trees = cur->by_session.at(std::string(session_id)).trees;
      for (const auto& tr : trees) {
        if (tr.id == prep.tree_id) { exists = true; break; }
      }
      if (!exists && trees.size() >= 30) {
        res.error = "At most 30 task trees; remove an unused tree first";
        return res;
      }
    }

    res.tree_id = prep.tree_id;
    if (exists) { res.reused = true; selectTree(session_id, prep.tree_id); }
    else persistOrApply(session_id, "import", prep.import_payload, now_ts);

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

  TimelineRemoveResult removeTree(std::string_view session_id, std::string_view tree_id, bool draft_only) override {
    TimelineRemoveResult res;
    if (session_id.empty() || tree_id.empty()) { res.error = "Invalid remove target"; return res; }
    std::string title;
    bool has_turn = false, found = false;
    if (const auto cur = snapshot(); cur->by_session.contains(std::string(session_id))) {
      const auto& sview = cur->by_session.at(std::string(session_id));
      has_turn = sview.has_turn;
      for (const auto& tr : sview.trees) {
        if (tr.id == tree_id) { found = true; title = tr.title; break; }
      }
    }
    if (draft_only && has_turn) {
      res.error = "This conversation has started. Remove the task tree from its menu instead.";
      return res;
    }
    if (!found) return res;
    persistOrApply(session_id, "remove",
                   {{"version", 1}, {"sessionId", std::string(session_id)},
                    {"treeId", utf::capUtf8Prefix(trimAscii(tree_id), 80)}},
                   nowEpochMs());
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
        applyTimelineRecord(rebuilt, etype, data, llm::jsonInt64Or(data, "timestampMs", 0));
      }
    }
    std::function<void()> notify;
    {
      std::scoped_lock lk(mu_);
      const std::string sid(session_id);
      hydrated_sessions_.insert(sid);
      ++session_live_gen_[sid];
      if (!rebuilt.trees.empty()) ever_had_tree_.insert(sid);
      auto next = std::make_shared<TimelineSnapshot>(*snap_);
      if (saw_any || has_turn) next->by_session[sid] = std::move(rebuilt);
      else next->by_session.erase(sid);
      snap_ = std::move(next);
      notify = ui_notify_;
    }
    if (notify) notify();
  }

  // 冷会话续跑时从活跃会话日志惰性恢复时间线状态；通过代际号校验避免过期回放覆盖并发实时事件
  void ensureHydratedFromLive(std::string_view session_id) override {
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

    for (int attempt = 0; attempt < 4; ++attempt) {
      uint64_t start_gen = 0;
      {
        std::scoped_lock lk(mu_);
        if (hydrated_sessions_.contains(sid)) return;
        start_gen = session_live_gen_[sid];
      }
      SessionTimelineView rebuilt;
      rebuilt.session_id = sid;
      bool saw_any = false;
      uint64_t max_seq = 0;
      live->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
        for (const auto& ev : evs) {
          if (ev.seq > max_seq) max_seq = ev.seq;
          if (ev.type == "turn/start") rebuilt.has_turn = true;
          if (ev.type.starts_with("plugin:timeline") || ev.type == "session/end-seed") {
            if (ev.type.starts_with("plugin:timeline")) saw_any = true;
            applyTimelineRecord(rebuilt, ev.type, ev.data, ev.time_ms);
          }
        }
      });
      std::function<void()> notify;
      {
        std::scoped_lock lk(mu_);
        if (hydrated_sessions_.contains(sid)) return;
        if (session_live_gen_[sid] != start_gen) {
          // 读盘期间有并发 applyLiveEvent 写入，基于最新日志重试，绝不覆盖实时视图
          continue;
        }
        hydrated_sessions_.insert(sid);
        if (max_seq > 0) {
          auto& cur_max = hydrated_max_seq_[sid];
          if (max_seq > cur_max) cur_max = max_seq;
        }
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
      if (notify) notify();
      return;
    }
  }

  // 构建轮首时间线运行时状态快照，同一轮内跨步复用以保护 KV Cache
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
      hydrated_max_seq_.erase(sid);
      session_live_gen_.erase(sid);
      disposed_cb = session_disposed_notify_;
    }
    if (disposed_cb) disposed_cb(sid);
  }

private:
  mutable std::mutex mu_;
  std::shared_ptr<const TimelineSnapshot> snap_;
  std::weak_ptr<agent::SessionManager> weak_smgr_;
  std::shared_ptr<compat::ConfigStore> config_store_;
  std::string language_ = "ui";
  int reminder_iterations_ = 24;
  std::unordered_map<std::string, int> steps_without_update_;
  std::unordered_map<std::string, std::pair<int, std::string>> turn_state_cache_;
  std::unordered_set<std::string> ever_had_tree_;
  std::unordered_set<std::string> hydrated_sessions_;
  std::unordered_map<std::string, uint64_t> hydrated_max_seq_;
  std::unordered_map<std::string, uint64_t> session_live_gen_;
  std::function<void()> ui_notify_;
  std::function<void(std::string)> first_tree_notify_;
  std::function<void(std::string)> session_disposed_notify_;
};

class TimelinePlugin final : public IPlugin {
public:
  Result<void> activate(PluginContext& ctx) override {
    if (auto check = validateTimelineConfig(ctx.config()); !check) {
      DSH_LOG_ERROR("timeline", check.error().code + ": " + check.error().message);
      return check.error();
    }
    svc_ = std::make_shared<TimelineServiceImpl>();
    svc_->bindHost(ctx.sessionManagerPtr(), ctx.configStore());
    svc_->updateConfig(ctx.config());
    ctx.provideService<TimelineService>(svc_);
    registerTimelineTools(ctx, svc_);

    auto svc = svc_;
    reports_ = std::make_shared<TimelineReportScheduler>(
        ctx.providersPtr(), ctx.service<llm::AuxiliaryModelService>(), ctx.sessionManagerPtr(), ctx.configStore(),
        ctx.threadPool(), ctx.stopToken(),
        [svc]() { return svc->snapshot(); },
        [svc](std::string_view sid, const nlohmann::json& payload) {
          const int64_t fallback = nowEpochMs();
          const int64_t ts = (payload.is_object() && payload.contains("report") && payload["report"].is_object())
                                 ? llm::jsonInt64Or(payload["report"], "end", fallback)
                                 : llm::jsonInt64Or(payload, "timestampMs", fallback);
          svc->persistOrApply(sid, "report", payload, ts);
        },
        [svc](std::string_view sid, std::string rep_id, std::string msg) {
          svc->persistOrApply(sid, "failure",
                              {{"version", 1}, {"sessionId", std::string(sid)}, {"id", std::move(rep_id)}, {"message", std::move(msg)}},
                              nowEpochMs());
        });
    applyReportsConfig();
    reports_->start();
    auto rep_sched = reports_;
    ctx.defer([rep_sched]() { rep_sched->shutdownAndDrain(); });

    ctx.on<agent::SessionEventNotice>([svc, rep_sched](const agent::SessionEventNotice& n) {
      if (n.event.type == "turn/start" && n.session.delegation_depth == 0) svc->markSessionHasTurn(n.session.session_id);
      if (n.event.type.starts_with("plugin:timeline")) {
        svc->applyLiveEvent(n.session.session_id, n.event.type, n.event.data, n.event.time_ms, n.event.seq);
      }
      rep_sched->onSessionEvent(n.session.session_id, n.session.delegation_depth, n.event);
    });

    // 运行时工具门禁：子智能体禁止调用任何 timeline_* 规划工具；replace_todo 开启时拦截 todo_write
    ctx.intercept<agent::ToolPreExecuteContext>([svc](agent::ToolPreExecuteContext& pre, const std::function<void()>& next) {
      if (pre.delegation_depth > 0 && isTimelinePlanningTool(pre.tool_name)) {
        pre.propose(agent::ApprovalDecision::Deny,
                    "The delegating agent owns the shared task tree. Report assigned IDs, progress, blockers, and results to your parent instead.");
      } else if (pre.tool_name == "todo_write" && svc->replaceTodo()) {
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
          // 1) 静态系统规划提示（language == "ui" 时解析为当前界面语言并显式注入）
          std::string body = (sref.delegation_depth > 0) ? kTimelineWorkerPrompt : kTimelineManagerPrompt;
          if (sref.delegation_depth == 0) {
            if (const std::string out_lang = svc->resolvedOutputLanguage(); !out_lang.empty()) {
              body += "\n\nWrite Timeline task titles, notes, and summaries in " + out_lang + ".";
            }
          }
          boot.extra_items.push_back(agent::SessionBootstrapItem{
              "system-prompt", "timeline:planning", std::move(body), {},
              agent::SessionBootstrapItem::Target::SystemPrompt, 450, false});

          // 2) 轮首运行时任务树/批注状态注入（timeline:state）
          if (sref.delegation_depth == 0) {
            if (std::string state_txt = svc->buildTurnStateContext(sref.session_id, boot.turn); !state_txt.empty()) {
              boot.extra_items.push_back(agent::SessionBootstrapItem{
                  "runtime-context", "timeline:state", std::move(state_txt), {},
                  agent::SessionBootstrapItem::Target::RuntimeContext, 450, true});
            }
          } else {
            // 子智能体彻底屏蔽 5 个 timeline_* 规划工具（含 PTC SDK 与标准工具表）
            for (const auto tool : kTimelinePlanningTools) boot.masked_tools.emplace(tool);
          }

          // 3) 统一遮蔽 todo_write
          if (svc->replaceTodo()) boot.masked_tools.insert("todo_write");
          next();
        });

    ctx.intercept<agent::StepPrepareContext>([svc, rep_sched](agent::StepPrepareContext& sp, const std::function<void()>& next) {
      if (svc->replaceTodo()) {
        sp.tool_schemas.erase(std::remove_if(sp.tool_schemas.begin(), sp.tool_schemas.end(),
                                             [](const llm::ToolSchema& s) { return s.name == "todo_write"; }),
                              sp.tool_schemas.end());
      }
      if (sp.session.delegation_depth > 0) {
        sp.tool_schemas.erase(std::remove_if(sp.tool_schemas.begin(), sp.tool_schemas.end(),
                                             [](const llm::ToolSchema& s) { return isTimelinePlanningTool(s.name); }),
                              sp.tool_schemas.end());
      } else {
        rep_sched->recordModelSelection(sp.session.session_id, sp.selection);
        if (svc->tickStepShouldRemind(sp.session.session_id)) {
          sp.tail_reminders.push_back("Timeline reminder: record recent task progress or blockers with `timeline_tasks` before continuing.");
        }
      }
      next();
    });

    registerTimelineSlashCommand(ctx, svc_);
    return Result<void>::success();
  }

  bool onConfigChanged(const nlohmann::json& new_config) override {
    if (auto check = validateTimelineConfig(new_config); !check) {
      DSH_LOG_ERROR("timeline", check.error().code + ": " + check.error().message);
      return false;
    }
    if (svc_) svc_->updateConfig(new_config);
    applyReportsConfig();
    return true;
  }

private:
  void applyReportsConfig() {
    if (!reports_ || !svc_) return;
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
