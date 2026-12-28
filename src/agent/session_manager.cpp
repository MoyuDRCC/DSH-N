#include "agent/session_manager.h"

#include "agent/exec_host_policy.h"
#include "agent/surface.h"
#include "compat/paths.h"

#include <algorithm>
#include <chrono>
#include <deque>
#if defined(_WIN32)
#  include <malloc.h>
#endif

namespace dsh::agent {

SessionManager::SessionManager(std::shared_ptr<compat::SessionStore> store,
                               std::shared_ptr<llm::ProviderRegistry> providers,
                               std::shared_ptr<ToolRegistry> tools,
                               std::shared_ptr<compat::AttachmentStore> attachments,
                               std::shared_ptr<EventBus> bus,
                               size_t max_inactive_resident)
    : store_(std::move(store)),
      providers_(std::move(providers)),
      tools_(std::move(tools)),
      attachments_(std::move(attachments)),
      bus_(std::move(bus)),
      max_inactive_resident_(std::max<size_t>(max_inactive_resident, 1)),
      lease_fence_(std::make_shared<LeaseFence>()) {
  if (bus_ && tools_) {
    std::weak_ptr<ToolRegistry> weak_tools = tools_;
    (void)bus_->subscribe<SessionDisposedNotice>([weak_tools](const SessionDisposedNotice& ev) {
      if (auto t = weak_tools.lock(); t && t->ptcRuntime()) {
        t->ptcRuntime()->disposeSession(ev.session_id);
      }
    });
  }
  if (bus_) {
    session_stop_sub_ = bus_->subscribe<WorkspaceSessionStopNotice>(
        [this](const WorkspaceSessionStopNotice& ev) { handleSessionStop(ev.session_ids); });
    session_deleted_sub_ = bus_->subscribe<WorkspaceSessionDeletedNotice>(
        [this](const WorkspaceSessionDeletedNotice& ev) { handleSessionDeleted(ev.session_ids); });
  }
}

void SessionManager::setRunningJobCheck(std::function<bool(std::string_view)> check) {
  std::scoped_lock lk(mu_);
  has_running_jobs_ = std::move(check);
}

void SessionManager::setWorldResolver(SessionWorldResolver resolver) {
  std::scoped_lock lk(mu_);
  world_resolver_ = std::move(resolver);
}

void SessionManager::setActiveWorktreeLookup(ActiveWorktreeLookup lookup) {
  std::scoped_lock lk(mu_);
  active_worktree_lookup_ = std::move(lookup);
}

void SessionManager::setInteractionGate(IUserInteractionGate* gate) {
  std::scoped_lock lk(mu_);
  interaction_gate_ = gate;
  for (auto& [_, e] : entries_) {
    if (e.live_agent) {
      e.live_agent->setInteractionGate(gate);
    }
  }
}

void SessionManager::setDefaultApprovalCallback(ApprovalCallback cb) {
  std::scoped_lock lk(mu_);
  default_approval_cb_ = std::move(cb);
  for (auto& [_, e] : entries_) {
    if (e.live_agent) {
      e.live_agent->setApprovalCallback(default_approval_cb_);
    }
  }
}

void SessionManager::setWakeupDriver(std::weak_ptr<ISessionWakeupDriver> driver) {
  std::scoped_lock lk(mu_);
  wakeup_driver_ = std::move(driver);
}

std::shared_ptr<ISessionWakeupDriver> SessionManager::wakeupDriver() const {
  std::scoped_lock lk(mu_);
  return wakeup_driver_.lock();
}

void SessionManager::setDefaultAgentOptions(AgentOptions defaults) {
  std::scoped_lock lk(mu_);
  default_opts_ = std::move(defaults);
}

AgentOptions SessionManager::defaultAgentOptions() const {
  std::scoped_lock lk(mu_);
  return default_opts_;
}

void SessionManager::pinSession(std::string_view session_id) {
  if (session_id.empty()) return;
  std::scoped_lock lk(mu_);
  auto& entry = entries_[std::string(session_id)];
  entry.session_id = std::string(session_id);
  ++entry.pin_count;
}

void SessionManager::unpinSession(std::string_view session_id) {
  if (session_id.empty()) return;
  std::scoped_lock lk(mu_);
  auto it = entries_.find(std::string(session_id));
  if (it != entries_.end() && it->second.pin_count > 0) {
    --it->second.pin_count;
  }
}

Result<std::vector<compat::SessionSummary>> SessionManager::refreshSummaries() {
  auto list = store_->listSessions();
  if (!list) return list.error();

  seedSummaries(list.value());
  return list;
}

void SessionManager::seedSummaries(const std::vector<compat::SessionSummary>& summaries) {
  if (summaries.empty()) return;
  std::scoped_lock lk(mu_);
  for (const auto& s : summaries) {
    if (s.header.id.empty()) continue;
    auto& entry = entries_[s.header.id];
    entry.session_id = s.header.id;
    // 活跃或冷缓存常驻会话保留已有 summary，避免滞后磁盘快照覆盖最新内存态
    if (entry.live_agent != nullptr || entry.cold_log.has_value()) continue;
    entry.summary = s;
  }
}

void SessionManager::upsertSummary(compat::SessionSummary summary) {
  if (summary.header.id.empty()) return;
  std::scoped_lock lk(mu_);
  const std::string id = summary.header.id;
  auto& entry = entries_[id];
  entry.session_id = id;
  entry.summary = std::move(summary);
}

Result<compat::LoadedSession> SessionManager::openColdRead(const std::filesystem::path& log_path) {
  auto loaded = store_->readSession(log_path);
  if (!loaded) return loaded.error();

  std::vector<EvictedResident> evicted;
  {
    std::scoped_lock lk(mu_);
    const std::string id = loaded.value().header.id;
    auto& entry = entries_[id];
    entry.session_id = id;
    if (entry.summary.header.id.empty()) {
      entry.summary.header = loaded.value().header;
    }
    entry.summary.log_path = compat::stripNativeLongPathPrefix(log_path);
    if (!entry.live_agent) {
      if (loaded.value().events.size() <= 800) {
        entry.state = ResidencyState::ColdRead;
        entry.cold_log = loaded.value();
        touchLruLocked(id);
        evicted = collectLruEvictionsLocked();
      } else {
        entry.cold_log.reset();
        entry.state = ResidencyState::MetadataOnly;
      }
    }
  }
  finishEvictionsUnlocked(std::move(evicted), true);
  return loaded;
}

Result<std::shared_ptr<AgentLoop>> SessionManager::attachForWrite(const std::filesystem::path& log_path,
                                                                  const AgentOptions& opts) {
  std::error_code ec;
  const std::filesystem::path norm_path = std::filesystem::weakly_canonical(log_path, ec);
  const std::wstring flight_key = (ec ? log_path : norm_path).wstring();

  // 按会话日志路径单飞合并并发挂载请求，避免前后台同时调用 openForWrite 抢占租约报 LEASE_HELD
  std::vector<EvictedResident> revoked;
  {
    std::unique_lock lk(mu_);
    attach_cv_.wait(lk, [&]() { return !in_flight_attaches_.contains(flight_key); });
    for (auto& [sid, entry] : entries_) {
      if (entry.live_agent && (entry.summary.log_path == log_path || entry.summary.log_path == norm_path)) {
        if (!entry.live_agent->writeHandleValid()) {
          // 追加失败已关闭写句柄：摘除失效实例，下一次挂载重开写句柄后重试
          EvictedResident ev;
          ev.session_id = entry.session_id;
          ev.live_agent = std::move(entry.live_agent);
          entry.state = ResidencyState::MetadataOnly;
          revoked.push_back(std::move(ev));
          continue;
        }
        entry.live_agent->setPreset(opts.preset);
        if (opts.interaction_gate) entry.live_agent->setInteractionGate(opts.interaction_gate);
        touchLruLocked(sid);
        return entry.live_agent;
      }
    }
    in_flight_attaches_.insert(flight_key);
  }
  finishEvictionsUnlocked(std::move(revoked), true);

  struct FlightReleaseGuard {
    SessionManager* self;
    std::wstring key;
    ~FlightReleaseGuard() {
      {
        std::scoped_lock lk(self->mu_);
        self->in_flight_attaches_.erase(key);
      }
      self->attach_cv_.notify_all();
    }
  } flight_guard{this, flight_key};

  // 先仅读取首帧 Header 获取 session_id（< 64KB），避免并发重挂载前白白全量解析大日志
  auto hdr_sum = store_->readHeader(log_path);
  if (!hdr_sum) return hdr_sum.error();

  const std::string id = hdr_sum.value().header.id;
  SessionWorldResolver resolver_copy;
  ActiveWorktreeLookup worktree_copy;
  IUserInteractionGate* gate_copy = nullptr;
  ApprovalCallback approval_cb_copy;
  std::vector<EvictedResident> pre_evicted;
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(id);
    if (it != entries_.end() && it->second.live_agent) {
      if (!it->second.live_agent->writeHandleValid()) {
        EvictedResident ev;
        ev.session_id = it->second.session_id;
        ev.live_agent = std::move(it->second.live_agent);
        it->second.state = ResidencyState::MetadataOnly;
        pre_evicted.push_back(std::move(ev));
      } else {
        it->second.live_agent->setPreset(opts.preset);
        if (opts.interaction_gate) it->second.live_agent->setInteractionGate(opts.interaction_gate);
        touchLruLocked(id);
        return it->second.live_agent;
      }
    }
    // 为即将挂载的实例预留空间，排除当前正在挂载的会话避免误淘汰自身 cold_log
    auto evicted = collectLruEvictionsLocked(1, id);
    pre_evicted.insert(pre_evicted.end(), std::make_move_iterator(evicted.begin()),
                       std::make_move_iterator(evicted.end()));
    resolver_copy = world_resolver_;
    worktree_copy = active_worktree_lookup_;
    gate_copy = interaction_gate_;
    approval_cb_copy = default_approval_cb_;
  }
  finishEvictionsUnlocked(std::move(pre_evicted), true);

  // 限时等待同路径已淘汰但仍被外部弱引用短暂持有的 AgentLoop 完成析构并归还磁盘写租约，避免无限阻塞
  {
    std::unique_lock llk(lease_fence_->mu);
    const bool released = lease_fence_->cv.wait_for(llk, std::chrono::seconds(5), [&]() {
      auto lit = lease_fence_->active_leases.find(flight_key);
      return lit == lease_fence_->active_leases.end() || lit->second == 0;
    });
    if (!released) {
      return Error::make(ErrorDomain::LockContention, "LEASE_HELD",
                         "Previous session runtime is still releasing write lease");
    }
  }

  // 单遍完成写租约获取、帧校验与内存事件表流式剪枝装载（避免挂载大历史会话时先堆满整份日志再裁剪导致高瞬时峰值）
  std::vector<compat::SessionEvent> compact_events;
  const bool keep_all_for_upload = opts.session_log_upload_enabled;
  bool did_compact_memory = false;
  std::optional<compat::SessionSeq> cold_pruned_seq;
  uint64_t inherited_event_count = 0;
  auto handle = store_->openForWrite(
      log_path,
      [&](compat::SessionEvent&& ev) {
        if (!keep_all_for_upload && isNonKernelTelemetryEvent(ev.type)) {
          did_compact_memory = true;
          return true;
        }
        if (compactEventForMemory(ev, false)) {
          did_compact_memory = true;
        }
        const bool is_replace = std::holds_alternative<compat::SurfaceReplace>(ev.surface_op);
        compact_events.push_back(std::move(ev));
        // 读盘途中每逢 SurfaceReplace 且驻留超过 1024 条即就地流式剪枝，同时保留收件箱事件待构造函数水合
        if (is_replace && compact_events.size() >= 1024u) {
          compat::SessionSeq cur_seq = cold_pruned_seq.value_or(0);
          if (pruneShadowedHistoryEvents(compact_events, &cur_seq, /*preserve_inbox_events=*/true)) {
            did_compact_memory = true;
            cold_pruned_seq = cold_pruned_seq ? std::max(*cold_pruned_seq, cur_seq) : cur_seq;
          }
        }
        return true;
      },
      &inherited_event_count);
  if (!handle) return handle.error();

  const compat::SessionHeader resolved_header = handle.value().header();
  const std::filesystem::path active_log_path = handle.value().logPath();

  AgentOptions resolved_opts = opts;
  resolved_opts.memory_compacted = did_compact_memory;
  resolved_opts.inherited_event_count = inherited_event_count;
  resolved_opts.pre_pruned_below_seq = cold_pruned_seq;
  if (!resolved_opts.world_resolver && resolver_copy) {
    resolved_opts.world_resolver = std::move(resolver_copy);
  }
  if (!resolved_opts.interaction_gate && gate_copy) {
    resolved_opts.interaction_gate = gate_copy;
  }
  if (!resolved_opts.active_worktree_of_session && worktree_copy) {
    resolved_opts.active_worktree_of_session = std::move(worktree_copy);
  }

  std::error_code norm_ec;
  const auto active_norm = std::filesystem::weakly_canonical(active_log_path, norm_ec);
  const std::wstring active_flight_key = (norm_ec ? active_log_path : active_norm).wstring();

  auto loop = makeTrackedAgentLoop(
      active_flight_key,
      std::move(handle.value()),
      std::move(compact_events),
      std::move(resolved_opts));
  if (approval_cb_copy) {
    loop->setApprovalCallback(std::move(approval_cb_copy));
  }

  std::vector<EvictedResident> post_evicted;
  {
    std::scoped_lock lk(mu_);
    auto& entry = entries_[id];
    entry.session_id = id;
    entry.summary.header = resolved_header;
    entry.summary.log_path = active_log_path;
    entry.flight_key = active_flight_key;
    entry.state = ResidencyState::LiveAttached;
    entry.cold_log.reset();
    entry.live_agent = loop;
    touchLruLocked(id);
    post_evicted = collectLruEvictionsLocked();
  }
  finishEvictionsUnlocked(std::move(post_evicted), true);
  return loop;
}

Result<std::shared_ptr<AgentLoop>> SessionManager::attachSessionById(std::string_view session_id) {
  if (auto live = findLiveSession(session_id)) {
    return live;
  }
  auto path = findKnownLogPath(session_id);
  if (!path.has_value()) {
    return Error::make(ErrorDomain::Io, "SESSION_NOT_FOUND",
                       "Session not found on disk: " + std::string(session_id));
  }
  AgentOptions opts = defaultAgentOptions();
  if (auto hdr = findKnownHeader(session_id)) {
    if (hdr->cwd.has_value() && !hdr->cwd->empty()) opts.workspace_root = *hdr->cwd;
    if (hdr->agent_preset.has_value() && !hdr->agent_preset->empty()) opts.preset = *hdr->agent_preset;
  }
  return attachForWrite(*path, opts);
}

Result<std::shared_ptr<AgentLoop>> SessionManager::createAndAttach(
    const compat::SessionHeader& header,
    const AgentOptions& opts,
    const std::vector<compat::SessionEvent>& seed,
    const compat::SessionCreateOptions& create_options) {
  std::vector<compat::SessionEvent> seed_for_create = seed;
  // 新建 SSH 工作区会话在首轮前写入上游同形单主机 allowed-hosts 记录；seed/fork 与新记录由各自继承路径负责。
  if (!header.is_seeded && !create_options.parent_source.has_value() &&
      !exec_host_policy::hasValidAllowedHostsRecord(seed_for_create)) {
    const std::string workspace = header.cwd.has_value() ? *header.cwd : opts.workspace_root;
    if (auto parsed = exec_host_policy::parseWorkspaceHost(workspace)) {
      if (exec_host_policy::isLocalAlias(parsed->first)) {
        return Error::make(ErrorDomain::Tool, "EXEC_HOST_ALIAS_CONFLICT",
                           exec_host_policy::aliasConflictMessage(parsed->first));
      }
      const std::vector<exec_host_policy::ExecHost> hosts = {
          exec_host_policy::ExecHost::exec(parsed->first, parsed->second)};
      if (auto valid = exec_host_policy::validateAllowedHosts(hosts); !valid) return valid.error();
      seed_for_create.push_back(exec_host_policy::makeAllowedHostsRecord(
          static_cast<compat::SessionSeq>(seed_for_create.size()), header.created_at_ms,
          hosts));
    }
  }
  // parentSource 路径由存储层从父已存前缀一次性发布完整历史，AgentLoop 仍以完整 seed 作为初始事件。
  auto handle = create_options.parent_source.has_value()
                    ? store_->createSession(header, {}, create_options)
                    : store_->createSession(header, seed_for_create, create_options);
  if (!handle) return handle.error();

  SessionWorldResolver resolver_copy;
  ActiveWorktreeLookup worktree_copy;
  IUserInteractionGate* gate_copy = nullptr;
  ApprovalCallback approval_cb_copy;
  {
    std::scoped_lock lk(mu_);
    resolver_copy = world_resolver_;
    worktree_copy = active_worktree_lookup_;
    gate_copy = interaction_gate_;
    approval_cb_copy = default_approval_cb_;
  }

  AgentOptions resolved_opts = opts;
  if (!resolved_opts.world_resolver && resolver_copy) {
    resolved_opts.world_resolver = std::move(resolver_copy);
  }
  if (!resolved_opts.interaction_gate && gate_copy) {
    resolved_opts.interaction_gate = gate_copy;
  }
  if (!resolved_opts.active_worktree_of_session && worktree_copy) {
    resolved_opts.active_worktree_of_session = std::move(worktree_copy);
  }

  const auto created_path = handle.value().logPath();
  std::error_code norm_ec;
  const auto created_norm = std::filesystem::weakly_canonical(created_path, norm_ec);
  const std::wstring created_flight_key = (norm_ec ? created_path : created_norm).wstring();
  if (header.is_seeded && create_options.inherited_event_count.has_value()) {
    resolved_opts.inherited_event_count = *create_options.inherited_event_count;
  } else if (header.is_seeded && !seed_for_create.empty()) {
    // 精确扫描至最后一条 session/end-seed { inherited: true }，兼容多层嵌套分叉（fork-of-fork）并排除其后追加的重置事件
    std::optional<size_t> last_inherited;
    std::optional<size_t> last_any;
    for (size_t i = 0; i < seed_for_create.size(); ++i) {
      if (seed_for_create[i].type != "session/end-seed") continue;
      last_any = i;
      if (seed_for_create[i].data.is_object() && seed_for_create[i].data.value("inherited", false)) {
        last_inherited = i;
      }
    }
    resolved_opts.inherited_event_count = last_inherited.value_or(last_any.value_or(seed_for_create.size() - 1));
  }
  auto loop = makeTrackedAgentLoop(
      created_flight_key,
      std::move(handle.value()),
      seed_for_create,
      std::move(resolved_opts));
  if (approval_cb_copy) {
    loop->setApprovalCallback(std::move(approval_cb_copy));
  }

  std::vector<EvictedResident> evicted;
  {
    std::scoped_lock lk(mu_);
    auto& entry = entries_[header.id];
    entry.session_id = header.id;
    entry.summary.header = header;
    entry.summary.log_path = created_path;
    entry.flight_key = created_flight_key;
    entry.state = ResidencyState::LiveAttached;
    entry.live_agent = loop;
    touchLruLocked(header.id);
    evicted = collectLruEvictionsLocked();
  }
  if (bus_) {
    const bool is_sub = header.origin.has_value() && *header.origin == "subagent";
    bus_->publish(SessionCreatedNotice{header.id, is_sub, opts.creator_workspace_id});
  }
  finishEvictionsUnlocked(std::move(evicted), true);
  return loop;
}

std::shared_ptr<AgentLoop> SessionManager::findLiveSession(std::string_view session_id) const {
  std::scoped_lock lk(mu_);
  auto it = entries_.find(std::string(session_id));
  if (it != entries_.end() && it->second.live_agent && it->second.live_agent->writeHandleValid())
    return it->second.live_agent;
  return nullptr;
}

size_t SessionManager::liveSessionCount() const {
  std::scoped_lock lk(mu_);
  size_t count = 0;
  for (const auto& [_, e] : entries_) {
    if (e.live_agent != nullptr) ++count;
  }
  return count;
}

std::optional<compat::SessionSummary> SessionManager::lookupAndCacheSummary(
    std::string_view session_id) const {
  if (session_id.empty() || !store_) return std::nullopt;
  auto found = store_->findSessionById(session_id);
  if (!found.has_value()) return std::nullopt;

  // 锁外单会话定位命中后回填 entries_，常驻会话（live_agent / cold_log）保留已有 summary
  std::scoped_lock lk(mu_);
  const std::string& id = found->header.id;
  auto& entry = entries_[id];
  entry.session_id = id;
  if (entry.live_agent == nullptr && !entry.cold_log.has_value()) {
    entry.summary = *found;
  }
  return found;
}

std::optional<compat::SessionHeader> SessionManager::findKnownHeader(std::string_view session_id) const {
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(std::string(session_id));
    if (it != entries_.end()) {
      if (it->second.live_agent) return it->second.live_agent->sessionHeader();
      if (it->second.cold_log.has_value()) return it->second.cold_log->header;
      if (!it->second.summary.header.id.empty()) return it->second.summary.header;
    }
  }
  if (auto found = lookupAndCacheSummary(session_id)) {
    return std::move(found->header);
  }
  return std::nullopt;
}

std::optional<std::filesystem::path> SessionManager::findKnownLogPath(std::string_view session_id) const {
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(std::string(session_id));
    if (it != entries_.end() && !it->second.summary.log_path.empty()) {
      return it->second.summary.log_path;
    }
  }
  if (auto found = lookupAndCacheSummary(session_id)) {
    if (!found->log_path.empty()) return std::move(found->log_path);
  }
  return std::nullopt;
}

std::vector<compat::SessionEvent> SessionManager::readKnownSessionEvents(std::string_view session_id) const {
  if (store_) {
    if (auto path = findKnownLogPath(session_id); path.has_value()) {
      if (auto loaded = store_->readSession(*path); loaded) {
        return std::move(loaded.value().events);
      }
    }
  }
  std::shared_ptr<AgentLoop> live;
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(std::string(session_id));
    if (it != entries_.end()) {
      if (it->second.live_agent) {
        live = it->second.live_agent;
      } else if (it->second.cold_log.has_value()) {
        return it->second.cold_log->events;
      }
    }
  }
  if (live) {
    if (auto snap = live->tryEventsSnapshot(); snap) {
      return std::move(snap.value());
    }
  }
  return {};
}

Result<std::vector<compat::SessionEvent>> SessionManager::readKnownSessionEventsChecked(
    std::string_view session_id) const {
  if (session_id.empty()) {
    return Error::make(ErrorDomain::Io, "SESSION_NOT_FOUND", "Session id is empty");
  }
  std::shared_ptr<AgentLoop> live;
  std::optional<compat::LoadedSession> cold;
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(std::string(session_id));
    if (it != entries_.end()) {
      if (it->second.live_agent) live = it->second.live_agent;
      else if (it->second.cold_log.has_value()) cold = it->second.cold_log;
    }
  }
  if (live) {
    auto snap = live->tryEventsSnapshot();
    if (!snap) return snap.error();
    return std::move(snap.value());
  }
  if (cold.has_value()) return std::move(cold->events);
  auto path = findKnownLogPath(session_id);
  if (!path.has_value()) {
    return Error::make(ErrorDomain::Io, "SESSION_NOT_FOUND",
                       "Session log not found: " + std::string(session_id));
  }
  if (!store_) {
    return Error::make(ErrorDomain::Io, "SESSION_STORE_UNAVAILABLE", "Session store is unavailable");
  }
  auto loaded = store_->readSession(*path);
  if (!loaded) return loaded.error();
  return std::move(loaded.value().events);
}

void SessionManager::releaseSettledSubagent(std::string_view session_id, const AgentLoop* expected) {
  if (session_id.empty() || !expected) return;
  std::shared_ptr<AgentLoop> dropped;
  std::wstring key;
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(std::string(session_id));
    if (it == entries_.end()) return;
    auto& e = it->second;
    // 仅在没有任何其他持有者且确为空闲结算态时回收，重挂载/并发唤醒/pin 路径自动跳过
    if (e.live_agent.get() != expected || e.live_agent.use_count() != 1 || e.pin_count) return;
    if (expected->status() != AgentStatus::Idle || expected->hasPendingTurnWork() ||
        expected->isGoalArmed() || expected->hasRunningBackgroundSubagents()) {
      return;
    }
    if (has_running_jobs_ && has_running_jobs_(e.session_id)) return;
    key = e.flight_key;
    if (key.empty()) {
      std::error_code ec;
      const auto normalized = std::filesystem::weakly_canonical(expected->logPath(), ec);
      key = (ec ? expected->logPath() : normalized).wstring();
    }
    // 占用写租约路径直到析构归还；期间同路径 attach 等待 lease，不会看到空窗后误挂两个 live loop。
    if (!in_flight_attaches_.insert(key).second) return;
    dropped = std::move(e.live_agent);
    e.cold_log.reset();
    e.state = ResidencyState::MetadataOnly;
    lru_order_.remove(e.session_id);
  }
  struct KeyReleaseGuard {
    SessionManager* self;
    std::wstring key;
    ~KeyReleaseGuard() {
      {
        std::scoped_lock lk(self->mu_);
        self->in_flight_attaches_.erase(key);
      }
      self->attach_cv_.notify_all();
    }
  } release_guard{this, std::move(key)};
  dropped.reset();
#if defined(_WIN32)
  _heapmin();
#endif
}

std::vector<compat::SessionSummary> SessionManager::listChildSessions(
    std::string_view parent_session_id,
    std::string_view origin_filter) const {
  std::vector<compat::SessionSummary> out;
  if (parent_session_id.empty()) return out;
  std::unordered_set<std::string> seen;
  {
    std::scoped_lock lk(mu_);
    for (const auto& [id, e] : entries_) {
      const auto& hdr = e.live_agent ? e.live_agent->sessionHeader()
                                     : (e.cold_log.has_value() ? e.cold_log->header : e.summary.header);
      if (!hdr.parent_session.has_value() || *hdr.parent_session != parent_session_id) continue;
      if (!origin_filter.empty() && hdr.origin.value_or("") != origin_filter) continue;
      compat::SessionSummary sum = e.summary;
      sum.header = hdr;
      seen.insert(id);
      out.push_back(std::move(sum));
    }
  }
  if (store_) {
    if (auto all = store_->listSessions(); all) {
      for (auto& s : all.value()) {
        if (seen.contains(s.header.id)) continue;
        if (!s.header.parent_session.has_value() || *s.header.parent_session != parent_session_id) continue;
        if (!origin_filter.empty() && s.header.origin.value_or("") != origin_filter) continue;
        out.push_back(std::move(s));
      }
    }
  }
  std::sort(out.begin(), out.end(), [](const compat::SessionSummary& a, const compat::SessionSummary& b) {
    return a.header.created_at_ms > b.header.created_at_ms;
  });
  return out;
}

std::vector<compat::SessionSummary> SessionManager::collectSubagentDescendants(
    std::string_view root_session_id) const {
  std::vector<compat::SessionSummary> out;
  if (root_session_id.empty()) return out;

  // 1) 锁外单次扫盘并合并内存活跃会话，优先保留非空 log_path 与最新 Header
  std::unordered_map<std::string, compat::SessionSummary> by_id;
  if (store_) {
    if (auto all = store_->listSessions(); all) {
      by_id.reserve(all.value().size() + 8);
      for (auto& s : all.value()) {
        if (s.header.id.empty()) continue;
        s.log_path = compat::stripNativeLongPathPrefix(s.log_path);
        by_id[s.header.id] = std::move(s);
      }
    }
  }

  {
    std::scoped_lock lk(mu_);
    for (const auto& [id, e] : entries_) {
      const auto& hdr = e.live_agent ? e.live_agent->sessionHeader()
                                     : (e.cold_log.has_value() ? e.cold_log->header : e.summary.header);
      const std::string& resolved_id = hdr.id.empty() ? id : hdr.id;
      if (resolved_id.empty()) continue;

      std::filesystem::path mem_path;
      if (e.live_agent && !e.live_agent->logPath().empty()) {
        mem_path = compat::stripNativeLongPathPrefix(e.live_agent->logPath());
      } else if (!e.summary.log_path.empty()) {
        mem_path = compat::stripNativeLongPathPrefix(e.summary.log_path);
      } else if (e.cold_log.has_value() && !e.cold_log->log_path.empty()) {
        mem_path = compat::stripNativeLongPathPrefix(e.cold_log->log_path);
      }

      auto it = by_id.find(resolved_id);
      if (it != by_id.end()) {
        if (!hdr.id.empty()) it->second.header = hdr;
        if (!mem_path.empty()) it->second.log_path = std::move(mem_path);
      } else {
        compat::SessionSummary sum = e.summary;
        if (!hdr.id.empty()) sum.header = hdr;
        else sum.header.id = resolved_id;
        sum.log_path = std::move(mem_path);
        by_id.emplace(resolved_id, std::move(sum));
      }
    }
  }

  // 2) 建立 parent_id -> subagent children 邻接表并对每层子节点按创建时间/ID 确定性排序
  std::unordered_map<std::string, std::vector<std::string>> children_by_parent;
  for (const auto& [id, sum] : by_id) {
    if (!compat::isSubagentOrigin(sum.header.origin)) continue;
    if (!sum.header.parent_session.has_value() || sum.header.parent_session->empty()) continue;
    children_by_parent[*sum.header.parent_session].push_back(id);
  }
  for (auto& [_, children] : children_by_parent) {
    std::sort(children.begin(), children.end(), [&](const std::string& a, const std::string& b) {
      const auto& sa = by_id.at(a);
      const auto& sb = by_id.at(b);
      if (sa.header.created_at_ms != sb.header.created_at_ms) {
        return sa.header.created_at_ms < sb.header.created_at_ms;
      }
      return a < b;
    });
  }

  // 3) O(N) BFS 遍历全部委托子代理后代（visited 集合防环）
  std::unordered_set<std::string> visited;
  visited.emplace(root_session_id);
  std::deque<std::string> queue;
  queue.emplace_back(root_session_id);

  while (!queue.empty()) {
    const std::string cur = std::move(queue.front());
    queue.pop_front();
    auto cit = children_by_parent.find(cur);
    if (cit == children_by_parent.end()) continue;
    for (const auto& child_id : cit->second) {
      if (!visited.insert(child_id).second) continue;
      auto bit = by_id.find(child_id);
      if (bit != by_id.end()) {
        out.push_back(bit->second);
      }
      queue.push_back(child_id);
    }
  }
  return out;
}

std::string SessionManager::resolveRootSessionId(std::string_view session_id) const {
  std::string cur(session_id);
  if (cur.empty()) return cur;
  for (int guard = 0; guard < 32; ++guard) {
    auto hdr = findKnownHeader(cur);
    if (!hdr.has_value()) return {};
    if (!compat::isHiddenChildOrigin(hdr->origin)) return cur;
    if (!hdr->parent_session.has_value() || hdr->parent_session->empty()) return {};
    cur = *hdr->parent_session;
  }
  return {};
}

size_t SessionManager::residentCount() const {
  std::scoped_lock lk(mu_);
  size_t count = 0;
  for (const auto& [_, e] : entries_) {
    if (e.cold_log.has_value() || e.live_agent != nullptr) {
      ++count;
    }
  }
  return count;
}

void SessionManager::evictIdleSessions() {
  std::vector<EvictedResident> evicted;
  {
    std::scoped_lock lk(mu_);
    evicted = collectLruEvictionsLocked();
  }
  finishEvictionsUnlocked(std::move(evicted), true);
}

void SessionManager::releaseLargeIdleSession(const std::string& session_id) {
  auto loop = findLiveSession(session_id);
  if (!loop || loop->status() != AgentStatus::Idle) return;
  // 读盘事件使用原始长度，新事件累计主要动态载荷。
  const bool large = loop->withEventsRead([](const auto& events) {
    if (events.size() >= 4096) return true;
    // 覆盖工具参数、思考、差异及嵌套元数据，避免为估算额外序列化 JSON。
    auto measure = [](auto&& self, const nlohmann::json& node) -> size_t {
      if (node.is_string()) return node.get_ref<const std::string&>().size();
      size_t n = sizeof(node);
      if (node.is_structured()) for (const auto& child : node) n += self(self, child);
      return n;
    };
    size_t bytes = 0;
    for (const auto& ev : events) {
      bytes += (ev.raw_data_bytes ? ev.raw_data_bytes : measure(measure, ev.data)) +
               ev.packed_tool_content.size();
      if (bytes >= 8u * 1024u * 1024u) return true;
    }
    return false;
  });
  if (!large) return;

  const bool has_bg_subagents = loop->hasRunningBackgroundSubagents();
  if (has_bg_subagents) return;

  std::wstring key;
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(session_id);
    // 唯一持有者应为管理器和此处的局部引用。挂载者、审批、排队任务与后台子代理仍活跃时不释放。
    if (it == entries_.end() || it->second.live_agent != loop || loop.use_count() != 2 ||
        it->second.pin_count || loop->status() != AgentStatus::Idle || loop->hasPendingTurnWork() ||
        loop->isGoalArmed() || (has_running_jobs_ && has_running_jobs_(session_id))) {
      return;
    }
    key = it->second.flight_key;
    if (key.empty()) {
      std::error_code ec;
      const auto normalized = std::filesystem::weakly_canonical(loop->logPath(), ec);
      key = (ec ? loop->logPath() : normalized).wstring();
    }
    if (!in_flight_attaches_.insert(key).second) return;
    it->second.live_agent.reset();
    it->second.state = ResidencyState::MetadataOnly;
    lru_order_.remove(session_id);
  }
  // 析构大事件表和归还写租约期间只阻塞同一路径的重新挂载；使用 RAII 保证异常下必解 flight_key
  struct KeyReleaseGuard {
    SessionManager* self;
    std::wstring key;
    ~KeyReleaseGuard() {
      {
        std::scoped_lock lk(self->mu_);
        self->in_flight_attaches_.erase(key);
      }
      self->attach_cv_.notify_all();
    }
  } release_guard{this, std::move(key)};
  loop.reset();
#if defined(_WIN32)
  _heapmin();
#endif
  // 仅卸载内存与写租约，不触发会话销毁通知，保留后台作业、插件状态和临时输出。
}

void SessionManager::touchLruLocked(const std::string& id) {
  lru_order_.remove(id);
  lru_order_.push_front(id);
}

std::shared_ptr<AgentLoop> SessionManager::makeTrackedAgentLoop(
    const std::wstring& flight_key,
    compat::SessionWriteHandle handle,
    std::vector<compat::SessionEvent> initial_events,
    AgentOptions resolved_opts) {
  auto fence = lease_fence_;
  auto* raw = new AgentLoop(std::move(handle), std::move(initial_events),
                            providers_, tools_, attachments_, bus_, std::move(resolved_opts));
  // 先构造带自定义删除器的 shared_ptr 再递增计数，保证构造期发生异常时不会泄漏计数或写租约
  std::shared_ptr<AgentLoop> tracked(raw, [fence, key = flight_key](AgentLoop* p) {
    delete p;
    {
      std::scoped_lock lk(fence->mu);
      auto it = fence->active_leases.find(key);
      if (it != fence->active_leases.end()) {
        if (it->second <= 1) fence->active_leases.erase(it);
        else --it->second;
      }
    }
    fence->cv.notify_all();
  });
  {
    std::scoped_lock lk(fence->mu);
    ++fence->active_leases[flight_key];
  }
  return tracked;
}

std::vector<SessionManager::EvictedResident> SessionManager::collectLruEvictionsLocked(
    size_t reserve, std::string_view exclude_session_id) {
  auto isEntryPinned = [this](const ResidentSessionEntry& e) {
    if (e.pin_count > 0) return true;
    if (!e.live_agent) return false;
    return e.live_agent.use_count() > 1 || e.live_agent->isGoalArmed() ||
           e.live_agent->status() != AgentStatus::Idle || e.live_agent->hasPendingTurnWork() ||
           e.live_agent->hasRunningBackgroundSubagents() ||
           (has_running_jobs_ && has_running_jobs_(e.session_id));
  };

  size_t inactive_resident = reserve;
  for (const auto& id : lru_order_) {
    if (!exclude_session_id.empty() && id == exclude_session_id) continue;
    auto it = entries_.find(id);
    if (it == entries_.end()) continue;
    const auto& e = it->second;
    if (!isEntryPinned(e) && (e.cold_log.has_value() || e.live_agent != nullptr)) {
      ++inactive_resident;
    }
  }

  std::vector<EvictedResident> out;
  for (auto it_lru = lru_order_.end(); it_lru != lru_order_.begin() && inactive_resident > max_inactive_resident_;) {
    --it_lru;
    if (!exclude_session_id.empty() && *it_lru == exclude_session_id) continue;
    auto it = entries_.find(*it_lru);
    if (it == entries_.end()) {
      it_lru = lru_order_.erase(it_lru);
      continue;
    }
    auto& e = it->second;
    if (isEntryPinned(e)) continue;
    if (e.cold_log.has_value() || e.live_agent != nullptr) {
      EvictedResident ev;
      ev.session_id = e.session_id;
      if (e.live_agent) {
        const std::wstring& key = e.flight_key;
        // 若同路径正在并发挂载则跳过，避免释放租约竞态；使用挂载时缓存的规范化路径避免锁内文件系统 I/O
        if (!key.empty() && !in_flight_attaches_.insert(key).second) continue;
        ev.flight_key = key;
        ev.live_agent = std::move(e.live_agent);
      }
      ev.cold_log = std::move(e.cold_log);
      e.cold_log.reset();
      e.state = ResidencyState::MetadataOnly;
      --inactive_resident;
      it_lru = lru_order_.erase(it_lru);
      out.push_back(std::move(ev));
    }
  }
  return out;
}

void SessionManager::finishEvictionsUnlocked(std::vector<EvictedResident> evicted, bool publish_disposed) {
  if (evicted.empty()) return;
  bool had_heavy = false;
  std::vector<std::wstring> keys;
  std::vector<std::string> disposed_ids;
  disposed_ids.reserve(evicted.size());
  for (auto& item : evicted) {
    if (item.live_agent) had_heavy = true;
    if (!item.flight_key.empty()) keys.push_back(std::move(item.flight_key));
    disposed_ids.push_back(std::move(item.session_id));
  }
  // 使用 RAII 守卫确保即使订阅回调抛异常，in_flight_attaches_ 也必被释放并唤醒等待线程
  struct BatchKeyReleaseGuard {
    SessionManager* self;
    std::vector<std::wstring> keys;
    ~BatchKeyReleaseGuard() {
      if (keys.empty()) return;
      {
        std::scoped_lock lk(self->mu_);
        for (const auto& k : keys) self->in_flight_attaches_.erase(k);
      }
      self->attach_cv_.notify_all();
    }
  } guard{this, std::move(keys)};

  for (auto& item : evicted) {
    item.live_agent.reset();
    item.cold_log.reset();
  }
#if defined(_WIN32)
  if (had_heavy) _heapmin();
#endif
  // 先发布会话销毁通知，再解除 in_flight_attaches_ 唤醒新挂载线程，避免滞后销毁通知误伤刚刚重挂载的新实例
  if (publish_disposed && bus_) {
    for (const auto& sid : disposed_ids) {
      bus_->publish(SessionDisposedNotice{sid});
    }
  }
}

void SessionManager::handleSessionStop(const std::vector<std::string>& session_ids) {
  // 先释放管理器持有的 loop 引用并取消运行，外部持有者随后释放后写租约才归还给删除预留。
  for (const auto& sid : session_ids) {
    std::shared_ptr<AgentLoop> loop;
    {
      std::scoped_lock lk(mu_);
      auto it = entries_.find(sid);
      if (it != entries_.end()) {
        loop = std::move(it->second.live_agent);
        it->second.live_agent.reset();
        it->second.cold_log.reset();
        it->second.state = ResidencyState::MetadataOnly;
        lru_order_.remove(sid);
      }
    }
    if (loop) loop->cancel({AgentCancelCause::Kind::Disposed, "session deleted"}, /*keep_inbox=*/true);
    loop.reset();
  }
  if (bus_) {
    for (const auto& sid : session_ids) bus_->publish(SessionDisposedNotice{sid});
  }
}

void SessionManager::handleSessionDeleted(const std::vector<std::string>& session_ids) {
  std::vector<std::shared_ptr<AgentLoop>> loops;
  {
    std::scoped_lock lk(mu_);
    for (const auto& sid : session_ids) {
      auto it = entries_.find(sid);
      if (it == entries_.end()) continue;
      if (it->second.live_agent) loops.push_back(std::move(it->second.live_agent));
      entries_.erase(it);
      lru_order_.remove(sid);
    }
  }
  // 正常流程 stop 已取消并发布销毁通知；这里仅兜底释放仍存活的 loop。
  for (auto& loop : loops) {
    if (loop) loop->cancel({AgentCancelCause::Kind::Disposed, "session deleted"}, /*keep_inbox=*/true);
    loop.reset();
  }
}

}  // namespace dsh::agent
