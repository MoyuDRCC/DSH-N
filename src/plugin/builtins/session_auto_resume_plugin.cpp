#include "plugin/builtins/builtin_registrars.h"
#include "plugin/services/session_auto_resume_service.h"

#include "base/crypto.h"
#include "base/log.h"
#include "base/time_utils.h"
#include "compat/session_types.h"
#include "compat/storage_json.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace dsh::plugin {

namespace {

constexpr std::string_view kContinuationPrompt =
    "The Harness was restarted while you were working in this session. The user wants you to continue the previous "
    "work. Review the conversation, check the outcome of any interrupted tool calls before repeating them, and "
    "continue from where you stopped. Subagents that were running were interrupted too and will not reply on their "
    "own; continue them or delegate again if you still need their results.";

struct RunningMarker {
  std::string title;
  bool awaiting_decision = false;
};

// 对齐原版 autoResumeDomain tables.runs 单条记录结构
struct AutoResumeRunRecord {
  int64_t started_at = 0;
  std::vector<AutoResumeReportItem> items;
};

// 检查磁盘日志最新回合是否确实被前序进程中断（未结束 / interrupted / disposed）
bool wasSessionLatestTurnInterrupted(const std::vector<compat::SessionEvent>& events,
                                     std::string* out_title = nullptr) {
  enum class State { None, Open, Interrupted, Ended };
  State st = State::None;
  for (const auto& ev : events) {
    if (ev.type == "session/title" && ev.data.is_object() && out_title != nullptr) {
      const std::string t = ev.data.value("title", std::string{});
      if (!t.empty()) *out_title = t;
    } else if (ev.type == "turn/start") {
      st = State::Open;
    } else if (ev.type == "turn/end") {
      std::string kind;
      std::string cancel_kind;
      if (ev.data.is_object() && ev.data.contains("reason") && ev.data["reason"].is_object()) {
        kind = ev.data["reason"].value("kind", std::string{});
        if (ev.data["reason"].contains("reason") && ev.data["reason"]["reason"].is_object()) {
          cancel_kind = ev.data["reason"]["reason"].value("kind", std::string{});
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
                               int64_t settle_ms)
      : storages_root_(std::move(storages_root)),
        session_mgr_(std::move(session_mgr)),
        pool_(pool),
        settle_ms_(std::clamp<int64_t>(settle_ms, 5000, 300'000)) {}

  ~SessionAutoResumeServiceImpl() override {
    stop();
  }

  void start() {
    bool prev_settled = true;
    std::vector<std::pair<std::string, RunningMarker>> candidates;
    {
      std::scoped_lock lk(mu_);
      loadStateLocked(prev_settled);
      for (const auto& [sid, mk] : running_) {
        candidates.emplace_back(sid, mk);
      }
      settled_ = false;
      crash_loop_guarded_ = !prev_settled && !candidates.empty();
      saveStateLocked();
    }

    // 启动持久稳定期计时线程：支持启动与每次手动 resumeSession 重新装填 settle_ms_ 倒计时
    armSettle();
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
          // 严格遵循 mu_ -> settle_mu_ 锁序复验 settle_gen_，杜绝到期瞬间与 resumeSession 重装的 TOCTOU 竞争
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

    if (candidates.empty()) return;

    auto self = shared_from_this();
    auto work = [self, prev_settled, candidates = std::move(candidates)]() {
      self->reconcileOnStartup(prev_settled, candidates);
    };
    if (pool_) pool_->submit(std::move(work));
    else work();
  }

  void stop() {
    {
      // 持 settle_mu_ 修改 stopping_ 再唤醒条件变量，彻底杜绝 lost-wakeup 导致的 join 死锁
      std::scoped_lock lk(settle_mu_);
      if (stopping_.exchange(true)) return;
    }
    settle_cv_.notify_all();
    if (settle_thread_.joinable()) settle_thread_.join();
  }

  void markGracefulShutdown() override {
    {
      std::scoped_lock lk(mu_);
      settled_ = true;
      saveStateLocked();
    }
    stop();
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

    const auto& ev = notice.event;
    if (ev.type == "turn/start") {
      std::scoped_lock lk(mu_);
      auto& mk = running_[notice.session.session_id];
      mk.awaiting_decision = false;
      saveStateLocked();
    } else if (ev.type == "session/title" && ev.data.is_object()) {
      const std::string t = ev.data.value("title", std::string{});
      if (t.empty()) return;
      std::scoped_lock lk(mu_);
      if (auto it = running_.find(notice.session.session_id); it != running_.end() && it->second.title != t) {
        it->second.title = t;
        saveStateLocked();
      }
    } else if (ev.type == "turn/end") {
      std::string kind;
      std::string cancel_kind;
      if (ev.data.is_object() && ev.data.contains("reason") && ev.data["reason"].is_object()) {
        kind = ev.data["reason"].value("kind", std::string{});
        if (ev.data["reason"].contains("reason") && ev.data["reason"]["reason"].is_object()) {
          cancel_kind = ev.data["reason"]["reason"].value("kind", std::string{});
        }
      }
      // 仅在非中断/非卸载关闭的正常结束时移除运行标记
      if (kind != "interrupted" && !(kind == "aborted" && cancel_kind == "disposed")) {
        std::scoped_lock lk(mu_);
        if (running_.erase(notice.session.session_id) > 0) {
          saveStateLocked();
        }
      }
    }
  }

  AutoResumeSnapshot snapshot() const override {
    AutoResumeSnapshot out;
    out.enabled = true;
    std::scoped_lock lk(mu_);
    out.crash_loop_guarded = crash_loop_guarded_;
    for (const auto& [sid, mk] : running_) {
      if (mk.awaiting_decision) {
        out.awaiting_decision.push_back({sid, mk.title});
      }
    }
    out.last_report = last_report_;
    out.last_report_ms = last_report_ms_;
    return out;
  }

  void setUiNotify(std::function<void()> notify) override {
    std::scoped_lock lk(notify_mu_);
    ui_notify_ = std::move(notify);
  }

  void resumeSession(std::string_view session_id) override {
    const std::string sid(session_id);
    if (sid.empty()) return;
    std::string title;
    {
      std::scoped_lock lk(mu_);
      auto it = running_.find(sid);
      if (it == running_.end() || !it->second.awaiting_decision) return;
      // 同步清除 awaiting_decision 防双击重复续跑，并重装 settled 稳定期保护
      title = it->second.title;
      it->second.awaiting_decision = false;
      settled_ = false;
      saveStateLocked();
      armSettle();
    }
    fireUiNotify();
    auto self = shared_from_this();
    auto work = [self, sid, title = std::move(title)]() {
      auto item = self->deliverResumePrompt(sid, title);
      {
        std::scoped_lock lk(self->mu_);
        const int64_t now_ms = nowEpochMs();
        if (self->current_run_id_.empty()) {
          self->current_run_id_ = crypto::randomUuidV4();
          self->runs_[self->current_run_id_].started_at = now_ms;
        }
        auto& items = self->runs_[self->current_run_id_].items;
        items.erase(std::remove_if(items.begin(), items.end(),
                                   [&](const AutoResumeReportItem& x) { return x.session_id == sid; }),
                    items.end());
        items.push_back(std::move(item));
        self->syncLatestReportLocked();
        self->saveStateLocked();
      }
      self->fireUiNotify();
    };
    if (pool_) pool_->submit(std::move(work));
    else work();
  }

  void resumeAllPending() override {
    std::vector<std::string> ids;
    {
      std::scoped_lock lk(mu_);
      for (const auto& [sid, mk] : running_) {
        if (mk.awaiting_decision) ids.push_back(sid);
      }
    }
    for (const auto& id : ids) resumeSession(id);
  }

  void dismissPending(std::string_view session_id) override {
    {
      std::scoped_lock lk(mu_);
      running_.erase(std::string(session_id));
      saveStateLocked();
    }
    fireUiNotify();
  }

  void dismissAllPending() override {
    {
      std::scoped_lock lk(mu_);
      for (auto it = running_.begin(); it != running_.end();) {
        if (it->second.awaiting_decision) it = running_.erase(it);
        else ++it;
      }
      crash_loop_guarded_ = false;
      saveStateLocked();
    }
    fireUiNotify();
  }

  void dismissReport() override {
    {
      std::scoped_lock lk(mu_);
      runs_.clear();
      current_run_id_.clear();
      last_report_.clear();
      last_report_ms_ = 0;
      saveStateLocked();
    }
    fireUiNotify();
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

  void reconcileOnStartup(bool prev_settled,
                          const std::vector<std::pair<std::string, RunningMarker>>& candidates) {
    if (!session_mgr_ || stopping_.load()) return;

    std::vector<std::pair<std::string, std::string>> to_resume;
    bool state_dirty = false;
    for (const auto& [sid, mk] : candidates) {
      if (stopping_.load()) return;
      auto hdr = session_mgr_->findKnownHeader(sid);
      if (!hdr.has_value() || compat::isHiddenChildOrigin(hdr->origin)) {
        std::scoped_lock lk(mu_);
        running_.erase(sid);
        state_dirty = true;
        continue;
      }
      const auto evs = session_mgr_->readKnownSessionEvents(sid);
      std::string latest_title = mk.title;
      if (!wasSessionLatestTurnInterrupted(evs, &latest_title)) {
        std::scoped_lock lk(mu_);
        running_.erase(sid);
        state_dirty = true;
        continue;
      }
      if (!prev_settled || mk.awaiting_decision) {
        // 短时崩溃循环保护：标记等待用户确认，不自动触发
        std::scoped_lock lk(mu_);
        auto& entry = running_[sid];
        entry.title = latest_title;
        entry.awaiting_decision = true;
        crash_loop_guarded_ = true;
        state_dirty = true;
      } else {
        to_resume.emplace_back(sid, latest_title);
      }
    }

    if (!to_resume.empty()) {
      std::vector<AutoResumeReportItem> report;
      for (const auto& [sid, title] : to_resume) {
        if (stopping_.load()) break;
        report.push_back(deliverResumePrompt(sid, title));
      }
      if (!report.empty()) {
        std::scoped_lock lk(mu_);
        current_run_id_ = crypto::randomUuidV4();
        runs_[current_run_id_] = AutoResumeRunRecord{nowEpochMs(), std::move(report)};
        syncLatestReportLocked();
        state_dirty = true;
      }
    }

    if (state_dirty) {
      std::scoped_lock lk(mu_);
      saveStateLocked();
    }
    fireUiNotify();
  }

  AutoResumeReportItem deliverResumePrompt(const std::string& sid, const std::string& title) {
    AutoResumeReportItem item{sid, title, false, {}};
    if (!session_mgr_) {
      item.error = "SessionManager unavailable";
      return item;
    }
    auto drv = session_mgr_->wakeupDriver();
    if (drv) {
      auto wr = drv->wakeSession(sid, std::string(kContinuationPrompt), {{"kind", "session-auto-resume"}},
                                 agent::InboxTarget::NextTurn);
      if (!wr) {
        item.error = wr.error().message;
        std::scoped_lock lk(mu_);
        running_.erase(sid);
        return item;
      }
      item.resumed = true;
      DSH_LOG_INFO("auto-resume", "Queued continuation turn for interrupted session " + sid);
      return item;
    }
    auto attached = session_mgr_->attachSessionById(sid);
    if (!attached) {
      item.error = attached.error().message;
      std::scoped_lock lk(mu_);
      running_.erase(sid);
      return item;
    }
    nlohmann::json src = {{"kind", "session-auto-resume"}};
    attached.value()->enqueueMessageWithSource(
        std::string(kContinuationPrompt), std::move(src), agent::InboxTarget::NextTurn);
    item.resumed = true;
    DSH_LOG_INFO("auto-resume", "Queued continuation turn for interrupted session " + sid);
    return item;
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
    current_run_id_.clear();
    last_report_.clear();
    last_report_ms_ = 0;

    auto loaded = compat::loadSingleJsonUnit(storages_root_, "session_auto_resume", 1);
    if (!loaded) return;
    const auto& doc = loaded.value();
    if (doc.global.is_object()) {
      out_prev_settled = doc.global.value("settled", true);
    }
    if (auto tit = doc.tables.find("running"); tit != doc.tables.end()) {
      for (const auto& [sid, val] : tit->second) {
        if (!val.is_object()) continue;
        RunningMarker mk;
        mk.title = val.value("title", std::string{});
        mk.awaiting_decision = val.value("awaitingDecision", false);
        running_[sid] = std::move(mk);
      }
    }
    if (auto rit = doc.tables.find("runs"); rit != doc.tables.end()) {
      for (const auto& [run_id, val] : rit->second) {
        if (!val.is_object()) continue;
        AutoResumeRunRecord rec;
        rec.started_at = val.value("startedAt", int64_t{0});
        if (val.contains("items") && val["items"].is_array()) {
          for (const auto& r : val["items"]) {
            if (!r.is_object()) continue;
            const std::string sid = r.value("sessionId", std::string{});
            if (sid.empty()) continue;
            const std::string st = r.value("status", std::string{});
            rec.items.push_back({
                sid,
                r.value("title", std::string{}),
                st == "resumed",
                r.value("error", std::string{}),
                r.value("errorCode", std::string{}),
            });
          }
        }
        runs_[run_id] = std::move(rec);
      }
    }
    syncLatestReportLocked();
  }

  void saveStateLocked() const {
    compat::JsonUnitDocument doc;
    doc.name = "session_auto_resume";
    doc.version = 1;
    // 严格对齐原版 autoResumeDomain：global 仅允许 settled 字段（Zod .strict()）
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

  std::filesystem::path storages_root_;
  std::shared_ptr<agent::SessionManager> session_mgr_;
  ThreadPool* pool_ = nullptr;
  int64_t settle_ms_ = 30'000;

  mutable std::mutex mu_;
  bool settled_ = true;
  bool crash_loop_guarded_ = false;
  std::unordered_map<std::string, RunningMarker> running_;
  std::map<std::string, AutoResumeRunRecord> runs_;
  std::string current_run_id_;
  std::vector<AutoResumeReportItem> last_report_;
  int64_t last_report_ms_ = 0;

  void armSettle() {
    {
      std::scoped_lock lk(settle_mu_);
      settle_deadline_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(settle_ms_);
      settle_armed_ = true;
      ++settle_gen_;
    }
    settle_cv_.notify_all();
  }

  std::atomic<bool> stopping_{false};
  std::mutex settle_mu_;
  std::condition_variable settle_cv_;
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
    const int64_t settle_ms = ctx.config().value("settle_ms", int64_t{30'000});
    const auto storages_root = ctx.dshHome() / "storages";
    auto svc = std::make_shared<SessionAutoResumeServiceImpl>(
        storages_root, ctx.sessionManagerPtr(), ctx.threadPool(), settle_ms);
    ctx.provideService<SessionAutoResumeService>(svc);
    ctx.on<agent::SessionEventNotice>([svc](const agent::SessionEventNotice& ev) {
      svc->onSessionEvent(ev);
    });
    ctx.defer([svc]() { svc->stop(); });
    svc->start();
    return Result<void>::success();
  }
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
  m.config_schema = {
      {"settle_ms", "崩溃循环稳定期（毫秒）", "Crash-loop settle window (ms)",
       "进程平稳运行满此时长（默认 30000ms）后视为稳定；在此之前异常退出将触发启动确认保护。",
       "Duration (default 30000ms) the host must stay up before marking a run settled.",
       ConfigFieldKind::Int, 30000, 5000, 300000},
  };
  m.declared_components = {
      {"service", "session_auto_resume", "Interrupted session tracking & startup auto-resumption", true, false,
       "中断会话追踪与重启自动续跑服务"},
  };
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<SessionAutoResumePlugin>(); });
}

}  // namespace dsh::plugin
