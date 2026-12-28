#include "agent/multi/subagent.h"

#include "agent/session_repair.h"
#include "base/crypto.h"
#include "base/log.h"

#include <algorithm>

namespace dsh::agent {

namespace {

int64_t nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

}  // namespace

SubagentCoordinator::SubagentCoordinator(std::shared_ptr<SessionManager> session_mgr, int max_depth)
    : session_mgr_(std::move(session_mgr)), max_depth_(max_depth) {}

Result<std::shared_ptr<AgentLoop>> SubagentCoordinator::spawnChild(
    const compat::SessionHeader& parent_header,
    const AgentOptions& child_opts) {
  const int next_depth = parent_header.delegation_depth + 1;
  if (next_depth > max_depth_) {
    return Error::make(ErrorDomain::Tool, "DELEGATION_DEPTH_EXCEEDED",
                       "Subagent delegation depth limit exceeded (" + std::to_string(max_depth_) + ")");
  }

  compat::SessionHeader h;
  h.id = "subagent-" + crypto::randomUuidV4();
  h.created_at_ms = nowMs();
  h.cwd = parent_header.cwd;
  h.parent_session = parent_header.id;
  h.is_seeded = false;
  h.origin = "subagent";
  h.agent_preset = child_opts.preset;
  h.delegation_depth = next_depth;
  // 持久化子智能体继承的权限与固定 never 策略，保证 LRU 淘汰后冷重挂仍保留父会话权限边界
  const std::string init_preset =
      !child_opts.permission_preset.empty()
          ? normalizePermissionPreset(child_opts.permission_preset)
          : std::string(sandboxModeName(child_opts.sandbox_mode));
  const SandboxMode init_sandbox = sandboxModeForPermissionPreset(init_preset);
  std::vector<compat::SessionEvent> seed;
  seed.push_back({"permission/preset", 0, h.created_at_ms, {{"preset", init_preset}}});
  seed.push_back({"sandbox/mode", 1, h.created_at_ms, {{"mode", std::string(sandboxModeName(init_sandbox))}}});
  seed.push_back({"approval/policy", 2, h.created_at_ms, {{"policy", "never"}}});
  AgentOptions child = child_opts;
  child.creator_session_manager = session_mgr_;
  child.creator_session_id = parent_header.id;
  return session_mgr_->createAndAttach(h, child, seed);
}

Result<std::shared_ptr<AgentLoop>> SubagentCoordinator::forkChild(
    const compat::SessionHeader& parent_header,
    const std::vector<compat::SessionEvent>& parent_events,
    const AgentOptions& parent_opts) {
  const int next_depth = parent_header.delegation_depth + 1;
  if (next_depth > max_depth_) {
    return Error::make(ErrorDomain::Tool, "DELEGATION_DEPTH_EXCEEDED",
                       "Subagent fork delegation depth limit exceeded");
  }

  const int64_t ts = nowMs();
  const auto prefix_opt = completedStepPrefixCount(parent_events);
  if (!prefix_opt.has_value() || *prefix_opt == 0) {
    // 父会话尚无任何可继承的已存前缀：回退为全新子代理，不产生空种子分支。
    DSH_LOG_INFO("agent", "Subagent fork has no prefix; spawning fresh child from parent=" + parent_header.id);
    return spawnChild(parent_header, parent_opts);
  }
  const uint64_t safe_prefix = *prefix_opt;
  auto seed = compat::SessionStore::buildForkSeed(parent_events, safe_prefix, ts);
  // 新切点可能停在开放 turn 内，先补齐 V4 闭合事件，再清理分支点前的排队输入等运行态。
  auto closers = computeInterruptedTurnClosers(
      seed, static_cast<compat::SessionSeq>(seed.size()), ts, "forked");
  for (auto& ce : closers) seed.push_back(std::move(ce));
  auto resets = computeForkResetEvents(
      seed, static_cast<compat::SessionSeq>(seed.size()), ts, /*is_sidechat=*/false);
  for (auto& re : resets) {
    seed.push_back(std::move(re));
  }
  DSH_LOG_INFO("agent", "Forking subagent from parent=" + parent_header.id +
                            " safe_prefix=" + std::to_string(safe_prefix) +
                            "/" + std::to_string(parent_events.size()));

  compat::SessionHeader h;
  h.id = "fork-" + crypto::randomUuidV4();
  h.created_at_ms = ts;
  h.cwd = parent_header.cwd;
  h.parent_session = parent_header.id;
  h.is_seeded = true;
  h.origin = "subagent";
  const auto parent_ps = compat::resolveSessionPresetState(parent_header, parent_events);
  h.agent_preset = !parent_ps.recorded_preset.empty() ? parent_ps.recorded_preset : parent_opts.preset;
  h.delegation_depth = next_depth;
  AgentOptions child = parent_opts;
  child.creator_session_manager = session_mgr_;
  child.creator_session_id = parent_header.id;
  compat::SessionCreateOptions create_opts;
  create_opts.inherited_event_count = safe_prefix;
  compat::SessionForkParentSource source;
  source.session_id = parent_header.id;
  source.end_seq = safe_prefix;
  source.continuation.assign(seed.begin() + static_cast<std::ptrdiff_t>(safe_prefix), seed.end());
  create_opts.parent_source = std::move(source);
  return session_mgr_->createAndAttach(h, child, seed, create_opts);
}

// ---- LocalScheduler ----

LocalScheduler::~LocalScheduler() {
  stop();
}

void LocalScheduler::setCallback(TriggerCallback cb) {
  std::scoped_lock lk(mu_);
  cb_ = std::move(cb);
}

std::string LocalScheduler::scheduleOnce(std::string session_id, std::string prompt, int64_t delay_ms) {
  return scheduleRecurring(std::move(session_id), std::move(prompt), std::max<int64_t>(delay_ms, 1), 1);
}

std::string LocalScheduler::scheduleRecurring(std::string session_id, std::string prompt, int64_t interval_ms, int max_runs) {
  std::string id = "sched-" + crypto::randomUuidV4().substr(0, 8);
  scheduleWithId(id, std::move(session_id), std::move(prompt), interval_ms, max_runs);
  return id;
}

void LocalScheduler::scheduleWithId(std::string id,
                                    std::string session_id,
                                    std::string prompt,
                                    int64_t interval_ms,
                                    int max_runs) {
  ScheduledTask t;
  t.id = std::move(id);
  t.session_id = std::move(session_id);
  t.prompt = std::move(prompt);
  t.interval_ms = std::max<int64_t>(interval_ms, 10);
  t.max_runs = max_runs;
  t.next_fire = std::chrono::steady_clock::now() + std::chrono::milliseconds(t.interval_ms);

  {
    std::scoped_lock lk(mu_);
    tasks_.erase(std::remove_if(tasks_.begin(), tasks_.end(),
                                [&](const ScheduledTask& old) { return old.id == t.id; }),
                 tasks_.end());
    tasks_.push_back(std::move(t));
    ensureThreadStartedLocked();
  }
  cv_.notify_one();
}

bool LocalScheduler::cancel(std::string_view task_id) {
  std::scoped_lock lk(mu_);
  const size_t before = tasks_.size();
  tasks_.erase(std::remove_if(tasks_.begin(), tasks_.end(),
                              [&](const ScheduledTask& t) { return t.id == task_id; }),
               tasks_.end());
  const bool removed = tasks_.size() < before;
  if (removed) cv_.notify_one();
  return removed;
}

size_t LocalScheduler::activeCount() const {
  std::scoped_lock lk(mu_);
  return tasks_.size();
}

void LocalScheduler::stop() {
  {
    std::scoped_lock lk(mu_);
    stopping_ = true;
  }
  cv_.notify_all();
  if (worker_.joinable()) worker_.join();
}

void LocalScheduler::ensureThreadStartedLocked() {
  if (started_) return;
  started_ = true;
  worker_ = std::thread([this]() { loop(); });
}

void LocalScheduler::loop() {
  while (true) {
    std::vector<ScheduledTask> due;
    TriggerCallback cb_copy;
    {
      std::unique_lock lk(mu_);
      if (stopping_) return;
      if (tasks_.empty()) {
        // 无任务时彻底休眠阻塞，严格 0% CPU
        cv_.wait(lk, [this]() { return stopping_ || !tasks_.empty(); });
        continue;
      }

      auto earliest = tasks_.front().next_fire;
      for (const auto& t : tasks_) {
        if (t.next_fire < earliest) earliest = t.next_fire;
      }
      const auto now = std::chrono::steady_clock::now();
      if (now < earliest) {
        cv_.wait_until(lk, earliest);
        continue;
      }

      cb_copy = cb_;
      for (auto it = tasks_.begin(); it != tasks_.end();) {
        if (it->next_fire <= now) {
          ++it->runs_done;
          due.push_back(*it);
          if (it->max_runs > 0 && it->runs_done >= it->max_runs) {
            it = tasks_.erase(it);
          } else {
            it->next_fire = now + std::chrono::milliseconds(it->interval_ms);
            ++it;
          }
        } else {
          ++it;
        }
      }
    }
    if (cb_copy) {
      for (const auto& t : due) cb_copy(t);
    }
  }
}

}  // namespace dsh::agent
