#include "plugin/builtins/builtin_registrars.h"
#include "plugin/services/session_auto_resume_service.h"

#include "base/crypto.h"
#include "base/log.h"
#include "base/time_utils.h"
#include "compat/session_types.h"
#include "compat/storage_json.h"
#include "llm/types.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::plugin {

namespace {

constexpr std::string_view kContinuationPrompt =
    "The Harness was restarted while you were working in this session. The user wants you to continue the previous "
    "work. Review the conversation, check the outcome of any interrupted tool calls before repeating them, and "
    "continue from where you stopped. Subagents that were running were interrupted too and will not reply on their "
    "own; continue them or delegate again if you still need their results.";

enum class AutoResumePolicy : uint8_t {
  Resume,
  Ask,
  Off,
};

struct AutoResumeConfig {
  AutoResumePolicy policy = AutoResumePolicy::Resume;
  AutoResumePolicy unsettled_policy = AutoResumePolicy::Ask;
  int64_t settle_ms = 60'000;
  int concurrency = 2;
  int selection_limit = 10;
};

struct RunningMarker {
  std::string title;
  bool awaiting_decision = false;
};

// 自动恢复状态表 tables.runs 的单条运行记录结构
struct AutoResumeRunRecord {
  int64_t started_at = 0;
  std::vector<AutoResumeReportItem> items;
};

AutoResumePolicy parsePolicy(const nlohmann::json& cfg, const char* key, AutoResumePolicy fallback) {
  if (!cfg.is_object() || !cfg.contains(key) || !cfg[key].is_string()) return fallback;
  const std::string val = cfg[key].get<std::string>();
  if (val == "resume") return AutoResumePolicy::Resume;
  if (val == "ask") return AutoResumePolicy::Ask;
  if (val == "off") return AutoResumePolicy::Off;
  return fallback;
}

AutoResumeConfig parseConfig(const nlohmann::json& cfg) {
  AutoResumeConfig out;
  if (!cfg.is_object()) return out;
  out.policy = parsePolicy(cfg, "policy", AutoResumePolicy::Resume);
  out.unsettled_policy = parsePolicy(cfg, "unsettled_policy", AutoResumePolicy::Ask);
  out.settle_ms = std::clamp<int64_t>(llm::jsonInt64Or(cfg, "settle_ms", 60'000), 5000, 300'000);
  out.concurrency = std::clamp<int>(llm::jsonIntOr(cfg, "concurrency", 2), 1, 16);
  out.selection_limit = std::clamp<int>(llm::jsonIntOr(cfg, "selection_limit", 10), 1, 100);
  return out;
}

// 将底层存储、锁竞争与会话缺失错误映射为标准业务错误码
std::string mapSessionErrorCode(const Error& err) {
  if (err.code == "SESSION_NOT_FOUND" || err.code == "FILE_NOT_FOUND") {
    return "session/not-found";
  }
  if (err.domain == ErrorDomain::LockContention || err.code == "SESSION_LOCKED" || err.code == "LEASE_HELD" ||
      err.code == "SESSION_LEASE_RACE" || err.code == "SESSION_LEASE_FAILED" || err.code == "FILE_LOCK_TIMEOUT") {
    return "session/writer-held";
  }
  if (err.code == "AGENT_BUSY" || err.code == "SESSION_BUSY") {
    return "session/agent-busy";
  }
  return {};
}

// 检查磁盘日志最新回合是否确实被前序进程中断（未结束 / interrupted / disposed）
bool wasSessionLatestTurnInterrupted(const std::vector<compat::SessionEvent>& events,
                                     std::string* out_title = nullptr) {
  enum class State { None, Open, Interrupted, Ended };
  State st = State::None;
  for (const auto& ev : events) {
    if (ev.type == "session/title" && ev.data.is_object() && out_title != nullptr) {
      const std::string t = llm::jsonStrOr(ev.data, "title");
      if (!t.empty()) *out_title = t;
    } else if (ev.type == "turn/start") {
      st = State::Open;
    } else if (ev.type == "turn/end") {
      std::string kind;
      std::string cancel_kind;
      if (ev.data.is_object() && ev.data.contains("reason") && ev.data["reason"].is_object()) {
        kind = llm::jsonStrOr(ev.data["reason"], "kind");
        if (ev.data["reason"].contains("reason") && ev.data["reason"]["reason"].is_object()) {
          cancel_kind = llm::jsonStrOr(ev.data["reason"]["reason"], "kind");
        }
      }
      if (kind == "interrupted" || (kind == "aborted" && cancel_kind == "disposed")) {
        st = State::Interrupted;
      } else {
        st = State::Ended;
      }
    }
  }
  return st == State::Open || st == State::Interrupted;
}

class SessionAutoResumeServiceImpl final : public SessionAutoResumeService,
                                           public std::enable_shared_from_this<SessionAutoResumeServiceImpl> {
public:
  SessionAutoResumeServiceImpl(std::filesystem::path storages_root,
                               std::shared_ptr<agent::SessionManager> session_mgr,
                               ThreadPool* pool,
                               AutoResumeConfig cfg)
      : storages_root_(std::move(storages_root)),
        session_mgr_(std::move(session_mgr)),
        pool_(pool),
        cfg_(cfg) {}

  ~SessionAutoResumeServiceImpl() override {
    stop();
  }

  void start() {
    bool prev_settled = true;
    std::vector<std::pair<std::string, RunningMarker>> candidates;
    bool has_earlier = false;
    {
      std::scoped_lock lk(mu_);
      loadStateLocked(prev_settled);
      previous_run_settled_ = prev_settled;
      for (const auto& [sid, mk] : running_) {
        candidates.emplace_back(sid, mk);
      }
      // 启动即写入 settled=false，严格满 settle_ms 后由定时器翻转为 true
      settled_ = false;
      crash_loop_guarded_ = false;
      has_earlier = !earlier_runs_.empty();
      saveStateLocked();
      armSettleLocked(cfg_.settle_ms);
    }

    // 持久稳定期计时线程：仅在距启动或最近一次恢复满 settle_ms 后才写入 settled=true
    settle_thread_ = std::thread([this]() {
      std::unique_lock lk(settle_mu_);
      while (!stopping_.load()) {
        if (!settle_armed_) {
          settle_cv_.wait(lk, [&]() { return stopping_.load() || settle_armed_; });
          continue;
        }
        const uint64_t gen = settle_gen_;
        const auto deadline = settle_deadline_;
        settle_cv_.wait_until(lk, deadline, [&]() {
          return stopping_.load() || !settle_armed_ || settle_gen_ != gen;
        });
        if (stopping_.load()) return;
        if (!settle_armed_ || settle_gen_ != gen) continue;
        if (std::chrono::steady_clock::now() < deadline) continue;
        settle_armed_ = false;
        lk.unlock();
        {
          // 严格遵循 mu_ -> settle_mu_ 锁序复验 settle_gen_，杜绝到期与重装的竞态
          std::scoped_lock slk(mu_);
          std::scoped_lock tlk(settle_mu_);
          if (!stopping_.load() && settle_gen_ == gen && !settled_) {
            settled_ = true;
            saveStateLocked();
          }
        }
        lk.lock();
      }
    });

    if (candidates.empty()) {
      if (has_earlier) fireUiNotify();
      return;
    }

    // 将启动对账纳入 active_workers_ 并在任务退出时 RAII 释放，确保 stop() 完整排空
    {
      std::scoped_lock lk(mu_);
      if (stopping_.load()) return;
      ++active_workers_;
    }
    auto self = shared_from_this();
    std::shared_ptr<void> guard(nullptr, [self](void*) noexcept {
      {
        std::scoped_lock lk(self->mu_);
        if (self->active_workers_ > 0) --self->active_workers_;
      }
      self->workers_cv_.notify_all();
    });
    auto work = [self, g = std::move(guard), prev_settled, candidates = std::move(candidates)]() mutable {
      const bool should_pump = self->reconcileOnStartup(prev_settled, candidates);
      g.reset();
      if (should_pump && !self->stopping_.load()) self->pump();
    };
    if (pool_) pool_->submit(std::move(work));
    else work();
  }

  void stop() {
    {
      // 持 settle_mu_ 修改 stopping_ 再唤醒条件变量，避免 lost-wakeup；不改写 settled_
      std::scoped_lock lk(settle_mu_);
      if (stopping_.exchange(true)) return;
    }
    settle_cv_.notify_all();
    if (settle_thread_.joinable()) settle_thread_.join();

    // 等待在途恢复任务全部退出后再析构
    std::unique_lock lk(mu_);
    workers_cv_.wait(lk, [&]() { return active_workers_ == 0; });
  }

  void updateConfig(const AutoResumeConfig& next_cfg) {
    bool wake_settle = false;
    {
      std::scoped_lock lk(mu_);
      const int64_t prev_settle_ms = cfg_.settle_ms;
      cfg_ = next_cfg;
      if (!settled_ && cfg_.settle_ms != prev_settle_ms) {
        std::scoped_lock tlk(settle_mu_);
        if (settle_armed_) {
          settle_deadline_ = settle_armed_at_ + std::chrono::milliseconds(cfg_.settle_ms);
          ++settle_gen_;
          wake_settle = true;
        }
      }
    }
    if (wake_settle) settle_cv_.notify_all();
    pump();
    fireUiNotify();
  }

  void onSessionEvent(const agent::SessionEventNotice& notice) {
    if (stopping_.load() || notice.session.session_id.empty()) return;
    if (notice.session.delegation_depth > 0) return;
    if (session_mgr_) {
      if (auto hdr = session_mgr_->findKnownHeader(notice.session.session_id);
          hdr.has_value() && compat::isHiddenChildOrigin(hdr->origin)) {
        return;
      }
    }

    const std::string& sid = notice.session.session_id;
    const auto& ev = notice.event;
    if (ev.type == "turn/start") {
      bool ui_dirty = false;
      {
        std::scoped_lock lk(mu_);
        if (stopping_.load()) return;
        auto& mk = running_[sid];
        if (mk.awaiting_decision) {
          mk.awaiting_decision = false;
          ui_dirty = true;
        }
        if (auto it = items_.find(sid); it != items_.end()) {
          if (it->second.status == AutoResumeItemStatus::AwaitingDecision ||
              it->second.status == AutoResumeItemStatus::Queued) {
            eraseItemLocked(sid);
            ui_dirty = true;
          } else if (it->second.status == AutoResumeItemStatus::Resuming) {
            continued_by_user_.insert(sid);
          }
        }
        if (ui_dirty) updateCrashLoopGuardLocked();
        saveStateLocked();
      }
      if (ui_dirty && !stopping_.load()) fireUiNotify();
    } else if (ev.type == "session/title" && ev.data.is_object()) {
      const std::string t = llm::jsonStrOr(ev.data, "title");
      if (t.empty()) return;
      bool ui_dirty = false;
      {
        std::scoped_lock lk(mu_);
        if (stopping_.load()) return;
        bool marker_dirty = false;
        if (auto it = running_.find(sid); it != running_.end() && it->second.title != t) {
          it->second.title = t;
          marker_dirty = true;
        }
        if (auto it = items_.find(sid); it != items_.end() && it->second.title != t) {
          it->second.title = t;
          ui_dirty = true;
        }
        if (marker_dirty) saveStateLocked();
      }
      if (ui_dirty && !stopping_.load()) fireUiNotify();
    } else if (ev.type == "turn/end") {
      std::string kind;
      std::string cancel_kind;
      if (ev.data.is_object() && ev.data.contains("reason") && ev.data["reason"].is_object()) {
        kind = llm::jsonStrOr(ev.data["reason"], "kind");
        if (ev.data["reason"].contains("reason") && ev.data["reason"]["reason"].is_object()) {
          cancel_kind = llm::jsonStrOr(ev.data["reason"]["reason"], "kind");
        }
      }
      // 仅在非中断/非卸载关闭的正常结束时移除运行标记
      if (kind != "interrupted" && !(kind == "aborted" && cancel_kind == "disposed")) {
        std::scoped_lock lk(mu_);
        if (stopping_.load()) return;
        if (running_.erase(sid) > 0) saveStateLocked();
      }
    }
  }

  AutoResumeSnapshot snapshot() const override {
    AutoResumeSnapshot out;
    out.enabled = true;
    std::scoped_lock lk(mu_);
    out.previous_run_settled = previous_run_settled_;
    out.crash_loop_guarded = crash_loop_guarded_;
    out.selection_limit = cfg_.selection_limit;
    for (const auto& sid : item_order_) {
      auto it = items_.find(sid);
      if (it == items_.end()) continue;
      const auto& item = it->second;
      if (item.status == AutoResumeItemStatus::AwaitingDecision) {
        out.awaiting_decision.push_back({item.session_id, item.title});
      } else {
        out.progress_items.push_back(item);
      }
    }
    out.last_report = last_report_;
    out.last_report_ms = last_report_ms_;
    out.earlier_runs.reserve(earlier_runs_.size());
    for (const auto& [run_id, rec] : earlier_runs_) {
      if (!rec.items.empty()) {
        out.earlier_runs.push_back({run_id, rec.started_at, rec.items});
      }
    }
    std::sort(out.earlier_runs.begin(), out.earlier_runs.end(),
              [](const AutoResumeEarlierRun& a, const AutoResumeEarlierRun& b) {
                return a.started_at_ms < b.started_at_ms;
              });
    return out;
  }

  void setUiNotify(std::function<void()> notify) override {
    std::scoped_lock lk(notify_mu_);
    ui_notify_ = std::move(notify);
  }

  void resumeSession(std::string_view session_id) override {
    if (session_id.empty()) return;
    resumeSelected({std::string(session_id)});
  }

  void resumeSelected(const std::vector<std::string>& session_ids) override {
    if (session_ids.empty()) return;
    bool changed = false;
    {
      std::scoped_lock lk(mu_);
      for (const auto& sid : session_ids) {
        auto it = items_.find(sid);
        if (it == items_.end() || it->second.status != AutoResumeItemStatus::AwaitingDecision) continue;
        it->second.status = AutoResumeItemStatus::Queued;
        it->second.error.clear();
        it->second.error_code.clear();
        if (auto mit = running_.find(sid); mit != running_.end()) {
          mit->second.awaiting_decision = false;
        }
        queue_.push_back(sid);
        changed = true;
      }
      if (changed) {
        updateCrashLoopGuardLocked();
        saveStateLocked();
      }
    }
    if (!changed) return;
    fireUiNotify();
    pump();
  }

  void resumeAllPending() override {
    std::vector<std::string> ids;
    {
      std::scoped_lock lk(mu_);
      for (const auto& sid : item_order_) {
        auto it = items_.find(sid);
        if (it != items_.end() && it->second.status == AutoResumeItemStatus::AwaitingDecision) {
          ids.push_back(sid);
        }
      }
    }
    resumeSelected(ids);
  }

  void dismissPending(std::string_view session_id) override {
    const std::string sid(session_id);
    if (sid.empty()) return;
    bool changed = false;
    {
      std::scoped_lock lk(mu_);
      auto it = items_.find(sid);
      if (it != items_.end() && it->second.status == AutoResumeItemStatus::AwaitingDecision) {
        eraseItemLocked(sid);
        changed = true;
      }
      if (running_.erase(sid) > 0) changed = true;
      if (changed) {
        updateCrashLoopGuardLocked();
        saveStateLocked();
      }
    }
    if (changed) fireUiNotify();
  }

  void dismissAllPending() override {
    bool changed = false;
    {
      std::scoped_lock lk(mu_);
      std::vector<std::string> to_remove;
      for (const auto& sid : item_order_) {
        auto it = items_.find(sid);
        if (it != items_.end() && it->second.status == AutoResumeItemStatus::AwaitingDecision) {
          to_remove.push_back(sid);
        }
      }
      for (const auto& sid : to_remove) {
        eraseItemLocked(sid);
        running_.erase(sid);
        changed = true;
      }
      for (auto it = running_.begin(); it != running_.end();) {
        if (it->second.awaiting_decision) {
          it = running_.erase(it);
          changed = true;
        } else {
          ++it;
        }
      }
      if (changed) {
        updateCrashLoopGuardLocked();
        saveStateLocked();
      }
    }
    if (changed) fireUiNotify();
  }

  void dismissReport() override {
    bool changed = false;
    {
      std::scoped_lock lk(mu_);
      std::vector<std::string> settled_ids;
      for (const auto& sid : item_order_) {
        auto it = items_.find(sid);
        if (it != items_.end() &&
            (it->second.status == AutoResumeItemStatus::Resumed ||
             it->second.status == AutoResumeItemStatus::Failed)) {
          settled_ids.push_back(sid);
        }
      }
      for (const auto& sid : settled_ids) {
        eraseItemLocked(sid);
        changed = true;
      }
      if (!current_run_id_.empty()) {
        runs_.erase(current_run_id_);
        current_run_id_.clear();
        changed = true;
      }
      if (changed) {
        syncLatestReportLocked();
        saveStateLocked();
      }
    }
    if (changed) fireUiNotify();
  }

  void acknowledgeEarlierRun(std::string_view run_id) override {
    const std::string rid(run_id);
    if (rid.empty()) return;
    bool changed = false;
    {
      std::scoped_lock lk(mu_);
      if (earlier_runs_.erase(rid) > 0) changed = true;
      if (runs_.erase(rid) > 0) changed = true;
      if (changed) {
        syncLatestReportLocked();
        saveStateLocked();
      }
    }
    if (changed) fireUiNotify();
  }

private:
  void fireUiNotify() const {
    std::function<void()> fn;
    {
      std::scoped_lock lk(notify_mu_);
      fn = ui_notify_;
    }
    if (fn) fn();
  }

  // 检查指定会话在当前进程中是否已处于活跃运行态（防止插件热启停重复续跑）
  bool isSessionRunningInProcess(std::string_view sid) const {
    if (!session_mgr_) return false;
    if (auto live = session_mgr_->findLiveSession(sid)) {
      if (live->status() != agent::AgentStatus::Idle || live->isActivelyRunning()) {
        return true;
      }
    }
    if (auto drv = session_mgr_->wakeupDriver()) {
      if (drv->isSessionBusy(sid)) return true;
    }
    return false;
  }

  void upsertItemLocked(AutoResumeProgressItem item) {
    const std::string sid = item.session_id;
    if (items_.find(sid) == items_.end()) {
      item_order_.push_back(sid);
    }
    items_[sid] = std::move(item);
  }

  void eraseItemLocked(const std::string& sid) {
    items_.erase(sid);
    item_order_.erase(std::remove(item_order_.begin(), item_order_.end(), sid), item_order_.end());
  }

  void updateCrashLoopGuardLocked() {
    bool has_awaiting = false;
    for (const auto& [_, it] : items_) {
      if (it.status == AutoResumeItemStatus::AwaitingDecision) {
        has_awaiting = true;
        break;
      }
    }
    crash_loop_guarded_ = !previous_run_settled_ && has_awaiting;
  }

  bool reconcileOnStartup(bool prev_settled,
                          const std::vector<std::pair<std::string, RunningMarker>>& candidates) {
    if (!session_mgr_ || stopping_.load()) return false;

    AutoResumeConfig cfg;
    {
      std::scoped_lock lk(mu_);
      if (stopping_.load()) return false;
      cfg = cfg_;
    }
    const AutoResumePolicy selected = prev_settled ? cfg.policy : cfg.unsettled_policy;

    bool state_dirty = false;
    for (const auto& [sid, mk] : candidates) {
      if (stopping_.load()) return false;
      // 跳过当前进程中已在运行的 live session（如插件热重启），保留其原有运行标记
      if (isSessionRunningInProcess(sid)) continue;

      auto hdr = session_mgr_->findKnownHeader(sid);
      if (!hdr.has_value() || compat::isHiddenChildOrigin(hdr->origin)) {
        std::scoped_lock lk(mu_);
        if (stopping_.load()) return false;
        running_.erase(sid);
        state_dirty = true;
        continue;
      }

      // 此前尚未决定的条目在自动续跑策略下仍需继续询问；仅策略为 off 时放弃
      const AutoResumePolicy eff =
          (mk.awaiting_decision && selected == AutoResumePolicy::Resume) ? AutoResumePolicy::Ask : selected;
      if (eff == AutoResumePolicy::Off) {
        std::scoped_lock lk(mu_);
        if (stopping_.load()) return false;
        running_.erase(sid);
        state_dirty = true;
        continue;
      }

      const auto evs = session_mgr_->readKnownSessionEvents(sid);
      std::string latest_title = mk.title;
      if (!wasSessionLatestTurnInterrupted(evs, &latest_title)) {
        std::scoped_lock lk(mu_);
        if (stopping_.load()) return false;
        running_.erase(sid);
        state_dirty = true;
        continue;
      }

      std::scoped_lock lk(mu_);
      if (stopping_.load()) return false;
      auto& entry = running_[sid];
      entry.title = latest_title;
      if (eff == AutoResumePolicy::Ask) {
        entry.awaiting_decision = true;
        upsertItemLocked({sid, latest_title, AutoResumeItemStatus::AwaitingDecision, {}, {}});
      } else {
        entry.awaiting_decision = false;
        upsertItemLocked({sid, latest_title, AutoResumeItemStatus::Queued, {}, {}});
        queue_.push_back(sid);
      }
      state_dirty = true;
    }

    if (state_dirty) {
      std::scoped_lock lk(mu_);
      if (stopping_.load()) return false;
      updateCrashLoopGuardLocked();
      saveStateLocked();
    }
    if (stopping_.load()) return false;
    fireUiNotify();
    return true;
  }

  // 按 concurrency 上限并行派发排队中的会话恢复任务
  void pump() {
    std::vector<std::pair<std::string, std::string>> batch;
    {
      std::scoped_lock lk(mu_);
      const size_t limit = static_cast<size_t>(std::max(1, cfg_.concurrency));
      while (!stopping_.load() && active_workers_ + batch.size() < limit && !queue_.empty()) {
        std::string sid = std::move(queue_.front());
        queue_.pop_front();
        auto it = items_.find(sid);
        if (it == items_.end() || it->second.status != AutoResumeItemStatus::Queued) continue;
        it->second.status = AutoResumeItemStatus::Resuming;
        batch.emplace_back(sid, it->second.title);
      }
      active_workers_ += batch.size();
    }
    if (batch.empty()) return;
    if (!stopping_.load()) fireUiNotify();

    // 为每条恢复任务预建 RAII 守卫，防止线程池停机丢弃任务导致 active_workers_ 无法归零而死锁
    auto self = shared_from_this();
    for (auto& [sid, title] : batch) {
      std::shared_ptr<void> guard(nullptr, [self, sid](void*) noexcept {
        {
          std::scoped_lock lk(self->mu_);
          self->continued_by_user_.erase(sid);
          if (self->active_workers_ > 0) --self->active_workers_;
        }
        self->workers_cv_.notify_all();
      });
      auto task = [self, g = std::move(guard), sid = std::move(sid), title = std::move(title)]() mutable {
        self->runResumeWorker(sid, title);
        g.reset();
        bool should_pump = false;
        {
          std::scoped_lock lk(self->mu_);
          should_pump = !self->stopping_.load() && !self->queue_.empty();
        }
        if (should_pump) self->pump();
      };
      if (pool_) pool_->submit(std::move(task));
      else task();
    }
  }

  void runResumeWorker(const std::string& sid, const std::string& title) {
    auto isSuperseded = [&]() -> bool {
      if (stopping_.load()) return true;
      std::scoped_lock lk(mu_);
      return continued_by_user_.count(sid) > 0;
    };

    if (isSuperseded()) {
      {
        std::scoped_lock lk(mu_);
        eraseItemLocked(sid);
      }
      if (!stopping_.load()) fireUiNotify();
      return;
    }

    if (!session_mgr_) {
      finishItem(sid, title, false, "SessionManager unavailable", {});
      return;
    }

    // 检查会话是否正忙：若是用户刚刚触发的 turn/start 则静默跳过，否则上报 session/agent-busy
    if (isSessionRunningInProcess(sid)) {
      if (isSuperseded()) {
        {
          std::scoped_lock lk(mu_);
          eraseItemLocked(sid);
        }
        if (!stopping_.load()) fireUiNotify();
        return;
      }
      finishItem(sid, title, false, "Session agent is currently busy", "session/agent-busy");
      return;
    }

    if (!session_mgr_->findKnownHeader(sid).has_value()) {
      finishItem(sid, title, false, "Session no longer exists", "session/not-found");
      return;
    }

    const auto evs = session_mgr_->readKnownSessionEvents(sid);
    if (!wasSessionLatestTurnInterrupted(evs)) {
      {
        std::scoped_lock lk(mu_);
        if (stopping_.load()) return;
        running_.erase(sid);
        eraseItemLocked(sid);
        saveStateLocked();
      }
      if (!stopping_.load()) fireUiNotify();
      return;
    }

    // 投递续跑消息前必须将 settled=false 落盘并重装稳定期，防止续跑触发崩溃循环
    {
      std::scoped_lock lk(mu_);
      if (stopping_.load()) return;
      settled_ = false;
      saveStateLocked();
      armSettleLocked(cfg_.settle_ms);
    }

    if (isSuperseded()) {
      {
        std::scoped_lock lk(mu_);
        eraseItemLocked(sid);
      }
      if (!stopping_.load()) fireUiNotify();
      return;
    }

    auto drv = session_mgr_->wakeupDriver();
    if (drv) {
      auto wr = drv->wakeSession(sid, std::string(kContinuationPrompt), {{"kind", "session-auto-resume"}},
                                 agent::InboxTarget::NextTurn);
      if (!wr) {
        finishItem(sid, title, false, wr.error().message, mapSessionErrorCode(wr.error()));
        return;
      }
      DSH_LOG_INFO("auto-resume", "Queued continuation turn for interrupted session " + sid);
      finishItem(sid, title, true, {}, {});
      return;
    }

    auto attached = session_mgr_->attachSessionById(sid);
    if (!attached) {
      finishItem(sid, title, false, attached.error().message, mapSessionErrorCode(attached.error()));
      return;
    }
    attached.value()->enqueueMessageWithSource(
        std::string(kContinuationPrompt), {{"kind", "session-auto-resume"}}, agent::InboxTarget::NextTurn);
    DSH_LOG_INFO("auto-resume", "Queued continuation turn for interrupted session " + sid);
    finishItem(sid, title, true, {}, {});
  }

  void finishItem(const std::string& sid,
                  const std::string& title,
                  bool resumed,
                  const std::string& error,
                  const std::string& error_code) {
    {
      std::scoped_lock lk(mu_);
      if (stopping_.load()) return;
      if (!resumed) {
        // 另一实例持有写租约（session/writer-held）或会话正忙时保留运行标记，避免误删
        if (error_code != "session/writer-held" && error_code != "session/agent-busy") {
          running_.erase(sid);
        }
        DSH_LOG_WARN("auto-resume", "Failed to resume session " + sid +
                                        (error_code.empty() ? "" : " [" + error_code + "]") + ": " + error);
      }
      auto it = items_.find(sid);
      if (it != items_.end()) {
        it->second.status = resumed ? AutoResumeItemStatus::Resumed : AutoResumeItemStatus::Failed;
        it->second.error = error;
        it->second.error_code = error_code;
      } else {
        upsertItemLocked({sid, title,
                          resumed ? AutoResumeItemStatus::Resumed : AutoResumeItemStatus::Failed,
                          error, error_code});
      }
      persistCurrentRunReportLocked();
      saveStateLocked();
    }
    if (!stopping_.load()) fireUiNotify();
  }

  void persistCurrentRunReportLocked() {
    std::vector<AutoResumeReportItem> settled_items;
    for (const auto& sid : item_order_) {
      auto it = items_.find(sid);
      if (it == items_.end()) continue;
      if (it->second.status == AutoResumeItemStatus::Resumed ||
          it->second.status == AutoResumeItemStatus::Failed) {
        settled_items.push_back({
            it->second.session_id,
            it->second.title,
            it->second.status == AutoResumeItemStatus::Resumed,
            it->second.error,
            it->second.error_code,
        });
      }
    }
    if (settled_items.empty()) {
      if (!current_run_id_.empty()) {
        runs_.erase(current_run_id_);
        current_run_id_.clear();
      }
    } else {
      if (current_run_id_.empty()) {
        current_run_id_ = crypto::randomUuidV4();
        current_run_started_ms_ = nowEpochMs();
      }
      runs_[current_run_id_] = AutoResumeRunRecord{current_run_started_ms_, std::move(settled_items)};
    }
    syncLatestReportLocked();
  }

  // 从 tables.runs 中按 startedAt 选取最新一次执行结果同步给 UI 快照
  void syncLatestReportLocked() {
    last_report_.clear();
    last_report_ms_ = 0;
    const AutoResumeRunRecord* latest = nullptr;
    for (const auto& [run_id, rec] : runs_) {
      if (rec.items.empty()) continue;
      if (latest == nullptr || rec.started_at >= latest->started_at) {
        latest = &rec;
      }
    }
    if (latest != nullptr) {
      last_report_ = latest->items;
      last_report_ms_ = latest->started_at;
    }
  }

  void loadStateLocked(bool& out_prev_settled) {
    out_prev_settled = true;
    running_.clear();
    runs_.clear();
    earlier_runs_.clear();
    current_run_id_.clear();
    current_run_started_ms_ = 0;
    last_report_.clear();
    last_report_ms_ = 0;

    auto loaded = compat::loadSingleJsonUnit(storages_root_, "session_auto_resume", 1);
    if (!loaded) return;
    const auto& doc = loaded.value();
    if (doc.global.is_object()) {
      out_prev_settled = llm::jsonBoolOr(doc.global, "settled", true);
    }
    if (auto tit = doc.tables.find("running"); tit != doc.tables.end()) {
      for (const auto& [sid, val] : tit->second) {
        if (!val.is_object()) continue;
        RunningMarker mk;
        mk.title = llm::jsonStrOr(val, "title");
        mk.awaiting_decision = llm::jsonBoolOr(val, "awaitingDecision", false);
        running_[sid] = std::move(mk);
      }
    }
    if (auto rit = doc.tables.find("runs"); rit != doc.tables.end()) {
      for (const auto& [run_id, val] : rit->second) {
        if (!val.is_object()) continue;
        AutoResumeRunRecord rec;
        rec.started_at = llm::jsonInt64Or(val, "startedAt", 0);
        if (val.contains("items") && val["items"].is_array()) {
          for (const auto& r : val["items"]) {
            if (!r.is_object()) continue;
            const std::string sid = llm::jsonStrOr(r, "sessionId");
            if (sid.empty()) continue;
            const std::string st = llm::jsonStrOr(r, "status");
            rec.items.push_back({
                sid,
                llm::jsonStrOr(r, "title"),
                st == "resumed",
                llm::jsonStrOr(r, "error"),
                llm::jsonStrOr(r, "errorCode"),
            });
          }
        }
        if (!rec.items.empty()) {
          earlier_runs_[run_id] = rec;
          runs_[run_id] = std::move(rec);
        }
      }
    }
    syncLatestReportLocked();
  }

  void saveStateLocked() const {
    compat::JsonUnitDocument doc;
    doc.name = "session_auto_resume";
    doc.version = 1;
    // autoResumeDomain 的 global 字段严格限定仅包含 settled 键
    doc.global = {{"settled", settled_}};
    auto& run_tbl = doc.tables["running"];
    for (const auto& [sid, mk] : running_) {
      nlohmann::json v = nlohmann::json::object();
      if (!mk.title.empty()) v["title"] = mk.title;
      if (mk.awaiting_decision) v["awaitingDecision"] = true;
      run_tbl[sid] = std::move(v);
    }
    auto& runs_tbl = doc.tables["runs"];
    for (const auto& [run_id, rec] : runs_) {
      if (rec.items.empty()) continue;
      nlohmann::json items = nlohmann::json::array();
      for (const auto& r : rec.items) {
        nlohmann::json item = {
            {"sessionId", r.session_id},
            {"status", r.resumed ? "resumed" : "failed"},
        };
        if (!r.title.empty()) item["title"] = r.title;
        if (!r.error.empty()) item["error"] = r.error;
        if (!r.error_code.empty()) item["errorCode"] = r.error_code;
        items.push_back(std::move(item));
      }
      runs_tbl[run_id] = {
          {"startedAt", rec.started_at},
          {"items", std::move(items)},
      };
    }
    (void)compat::saveSingleJsonUnit(storages_root_, doc);
  }

  void armSettleLocked(int64_t settle_ms) {
    {
      std::scoped_lock lk(settle_mu_);
      settle_armed_at_ = std::chrono::steady_clock::now();
      settle_deadline_ = settle_armed_at_ + std::chrono::milliseconds(settle_ms);
      settle_armed_ = true;
      ++settle_gen_;
    }
    settle_cv_.notify_all();
  }

  std::filesystem::path storages_root_;
  std::shared_ptr<agent::SessionManager> session_mgr_;
  ThreadPool* pool_ = nullptr;

  mutable std::mutex mu_;
  AutoResumeConfig cfg_;
  bool previous_run_settled_ = true;
  bool settled_ = true;
  bool crash_loop_guarded_ = false;
  std::unordered_map<std::string, RunningMarker> running_;
  std::vector<std::string> item_order_;
  std::unordered_map<std::string, AutoResumeProgressItem> items_;
  std::deque<std::string> queue_;
  std::unordered_set<std::string> continued_by_user_;
  size_t active_workers_ = 0;
  std::condition_variable workers_cv_;
  std::map<std::string, AutoResumeRunRecord> runs_;
  std::map<std::string, AutoResumeRunRecord> earlier_runs_;
  std::string current_run_id_;
  int64_t current_run_started_ms_ = 0;
  std::vector<AutoResumeReportItem> last_report_;
  int64_t last_report_ms_ = 0;

  std::atomic<bool> stopping_{false};
  std::mutex settle_mu_;
  std::condition_variable settle_cv_;
  std::chrono::steady_clock::time_point settle_armed_at_{};
  std::chrono::steady_clock::time_point settle_deadline_{};
  bool settle_armed_ = false;
  uint64_t settle_gen_ = 0;
  std::thread settle_thread_;

  mutable std::mutex notify_mu_;
  std::function<void()> ui_notify_;
};

class SessionAutoResumePlugin final : public IPlugin {
public:
  Result<void> activate(PluginContext& ctx) override {
    const auto storages_root = ctx.dshHome() / "storages";
    svc_ = std::make_shared<SessionAutoResumeServiceImpl>(
        storages_root, ctx.sessionManagerPtr(), ctx.threadPool(), parseConfig(ctx.config()));
    auto svc = svc_;
    ctx.provideService<SessionAutoResumeService>(svc);
    ctx.on<agent::SessionEventNotice>([svc](const agent::SessionEventNotice& ev) {
      svc->onSessionEvent(ev);
    });
    ctx.defer([svc]() { svc->stop(); });
    svc->start();
    return Result<void>::success();
  }

  bool onConfigChanged(const nlohmann::json& new_config) override {
    if (svc_) svc_->updateConfig(parseConfig(new_config));
    return true;
  }

private:
  std::shared_ptr<SessionAutoResumeServiceImpl> svc_;
};

}  // namespace

void registerSessionAutoResumePlugin(PluginManager& mgr) {
  PluginManifest m;
  m.id = "session-auto-resume";
  m.package_name = "@deepseek-ai/dsh-session-auto-resume";
  m.name_zh = "会话续跑";
  m.name_en = "Session auto-resume";
  m.desc_zh =
      "重启后，继续退出前智能体仍在工作的会话。每个会话各开始一个新回合，会产生模型调用，因此退出并不会终止这些工作。"
      "如果上次启动后很快就退出，右上角会先弹出卡片，询问要继续哪些会话。";
  m.desc_en =
      "After a restart, continues the sessions whose agents were still working when the app quit. Each one starts a "
      "new turn, which uses model calls, so quitting does not stop the work. If the app quit soon after starting, a "
      "card at the top right first asks which ones to continue.";
  m.icon = "refresh";
  m.experimental = true;
  m.listed_by_default = false;
  m.default_enabled = false;
  const std::vector<std::pair<std::string, std::string>> policy_opts_zh = {
      {"resume", "自动继续"},
      {"ask", "弹出询问"},
      {"off", "关闭"},
  };
  const std::vector<std::pair<std::string, std::string>> policy_opts_en = {
      {"resume", "Resume automatically"},
      {"ask", "Ask in card"},
      {"off", "Off"},
  };
  m.config_schema = {
      {"policy", "稳定退出后恢复策略", "Policy after settled run",
       "上一次进程平稳运行满稳定期后退出时，对中断会话的处理方式。",
       "What to do with interrupted sessions after a previous run that settled.",
       ConfigFieldKind::Select, "resume", 0, 0, policy_opts_zh, policy_opts_en},
      {"unsettled_policy", "短时退出后恢复策略", "Policy after unsettled run",
       "上一次进程未满稳定期即退出时（防崩溃循环），对中断会话的处理方式。",
       "What to do with interrupted sessions after a previous run that stopped before settling.",
       ConfigFieldKind::Select, "ask", 0, 0, policy_opts_zh, policy_opts_en},
      {"settle_ms", "稳定期时长（毫秒）", "Settle window (ms)",
       "进程启动或最近一次恢复后平稳运行满此时长（默认 60000ms）视为稳定；提前退出将触发短时退出策略。",
       "Duration (default 60000ms) after startup or latest restoration before marking a run settled.",
       ConfigFieldKind::Int, 60000, 5000, 300000, {}, {}},
      {"concurrency", "最大并发恢复数", "Restoration concurrency",
       "同时恢复中断会话的最大并行数量（默认 2，范围 1–16）。",
       "Maximum number of interrupted sessions restored concurrently (default 2, range 1–16).",
       ConfigFieldKind::Int, 2, 1, 16, {}, {}},
      {"selection_limit", "逐条勾选上限", "Per-session selection limit",
       "待确认会话数不超过此上限（默认 10）时支持逐条勾选，超出后切换为全部继续或全部忽略模式。",
       "Maximum awaiting sessions listed individually (default 10); above this only all/none is shown.",
       ConfigFieldKind::Int, 10, 1, 100, {}, {}},
  };
  m.declared_components = {
      {"service", "session_auto_resume", "Interrupted session tracking & startup auto-resumption", true, false,
       "中断会话追踪与重启自动续跑服务"},
  };
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<SessionAutoResumePlugin>(); });
}

}  // namespace dsh::plugin
