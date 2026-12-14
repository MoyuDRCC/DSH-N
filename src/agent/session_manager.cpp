#include "agent/session_manager.h"

#include <algorithm>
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
      max_inactive_resident_(std::max<size_t>(max_inactive_resident, 1)) {
  if (bus_ && tools_) {
    std::weak_ptr<ToolRegistry> weak_tools = tools_;
    (void)bus_->subscribe<SessionDisposedNotice>([weak_tools](const SessionDisposedNotice& ev) {
      if (auto t = weak_tools.lock(); t && t->ptcRuntime()) {
        t->ptcRuntime()->disposeSession(ev.session_id);
      }
    });
  }
}

void SessionManager::setWorldResolver(SessionWorldResolver resolver) {
  std::scoped_lock lk(mu_);
  world_resolver_ = std::move(resolver);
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

  std::vector<std::string> evicted;
  {
    std::scoped_lock lk(mu_);
    const std::string id = loaded.value().header.id;
    auto& entry = entries_[id];
    entry.session_id = id;
    if (!entry.live_agent) {
      if (loaded.value().events.size() <= 800) {
        entry.state = ResidencyState::ColdRead;
        entry.cold_log = loaded.value();
        touchLruLocked(id);
        evicted = enforceLruLocked();
      } else {
        entry.cold_log.reset();
        entry.state = ResidencyState::MetadataOnly;
      }
    }
  }
  if (bus_) {
    for (const auto& id : evicted) {
      bus_->publish(SessionDisposedNotice{id});
    }
  }
  return loaded;
}

Result<std::shared_ptr<AgentLoop>> SessionManager::attachForWrite(const std::filesystem::path& log_path,
                                                                  const AgentOptions& opts) {
  std::error_code ec;
  const std::filesystem::path norm_path = std::filesystem::weakly_canonical(log_path, ec);
  const std::wstring flight_key = (ec ? log_path : norm_path).wstring();

  // 按会话日志路径单飞合并并发挂载请求，避免前后台同时调用 openForWrite 抢占租约报 LEASE_HELD
  {
    std::unique_lock lk(mu_);
    attach_cv_.wait(lk, [&]() { return !in_flight_attaches_.contains(flight_key); });
    for (auto& [sid, entry] : entries_) {
      if (entry.live_agent && (entry.summary.log_path == log_path || entry.summary.log_path == norm_path)) {
        entry.live_agent->setPreset(opts.preset);
        if (opts.interaction_gate) entry.live_agent->setInteractionGate(opts.interaction_gate);
        touchLruLocked(sid);
        return entry.live_agent;
      }
    }
    in_flight_attaches_.insert(flight_key);
  }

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
  IUserInteractionGate* gate_copy = nullptr;
  ApprovalCallback approval_cb_copy;
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(id);
    if (it != entries_.end() && it->second.live_agent) {
      it->second.live_agent->setPreset(opts.preset);
      if (opts.interaction_gate) it->second.live_agent->setInteractionGate(opts.interaction_gate);
      touchLruLocked(id);
      return it->second.live_agent;
    }
    resolver_copy = world_resolver_;
    gate_copy = interaction_gate_;
    approval_cb_copy = default_approval_cb_;
  }

  // 单遍完成写租约获取、帧校验与内存事件表瘦身装载（避免对大历史日志二次解压扫描），磁盘原始日志 100% 不动
  std::vector<compat::SessionEvent> compact_events;
  const bool keep_all_for_upload = opts.session_log_upload_enabled;
  bool did_compact_memory = false;
  uint64_t inherited_event_count = 0;
  auto handle = store_->openForWrite(
      log_path,
      [&](compat::SessionEvent&& ev) {
        if (!keep_all_for_upload && isNonKernelTelemetryEvent(ev.type)) {
          did_compact_memory = true;
          return true;
        }
        if (compactEventForMemory(ev, keep_all_for_upload)) {
          did_compact_memory = true;
        }
        compact_events.push_back(std::move(ev));
        return true;
      },
      &inherited_event_count);
  if (!handle) return handle.error();

  const compat::SessionHeader resolved_header = handle.value().header();
  const std::filesystem::path active_log_path = handle.value().logPath();

  AgentOptions resolved_opts = opts;
  resolved_opts.memory_compacted = did_compact_memory;
  resolved_opts.inherited_event_count = inherited_event_count;
  if (!resolved_opts.world_resolver && resolver_copy) {
    resolved_opts.world_resolver = std::move(resolver_copy);
  }
  if (!resolved_opts.interaction_gate && gate_copy) {
    resolved_opts.interaction_gate = gate_copy;
  }

  auto loop = std::make_shared<AgentLoop>(
      std::move(handle.value()),
      std::move(compact_events),
      providers_, tools_, attachments_, bus_, std::move(resolved_opts));
  if (approval_cb_copy) {
    loop->setApprovalCallback(std::move(approval_cb_copy));
  }

  std::vector<std::string> evicted;
  {
    std::scoped_lock lk(mu_);
    auto& entry = entries_[id];
    entry.session_id = id;
    entry.summary.header = resolved_header;
    entry.summary.log_path = active_log_path;
    entry.state = ResidencyState::LiveAttached;
    entry.cold_log.reset();
    entry.live_agent = loop;
    touchLruLocked(id);
    evicted = enforceLruLocked();
  }
  if (bus_) {
    for (const auto& ev_id : evicted) {
      bus_->publish(SessionDisposedNotice{ev_id});
    }
  }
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
    const std::vector<compat::SessionEvent>& seed) {
  auto handle = store_->createSession(header, seed);
  if (!handle) return handle.error();

  SessionWorldResolver resolver_copy;
  IUserInteractionGate* gate_copy = nullptr;
  ApprovalCallback approval_cb_copy;
  {
    std::scoped_lock lk(mu_);
    resolver_copy = world_resolver_;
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

  const auto created_path = handle.value().logPath();
  if (header.is_seeded && !seed.empty()) {
    resolved_opts.inherited_event_count = seed.size() - 1;
  }
  auto loop = std::make_shared<AgentLoop>(
      std::move(handle.value()),
      seed,
      providers_, tools_, attachments_, bus_, std::move(resolved_opts));
  if (approval_cb_copy) {
    loop->setApprovalCallback(std::move(approval_cb_copy));
  }

  std::vector<std::string> evicted;
  {
    std::scoped_lock lk(mu_);
    auto& entry = entries_[header.id];
    entry.session_id = header.id;
    entry.summary.header = header;
    entry.summary.log_path = created_path;
    entry.state = ResidencyState::LiveAttached;
    entry.live_agent = loop;
    touchLruLocked(header.id);
    evicted = enforceLruLocked();
  }
  if (bus_) {
    const bool is_sub = header.origin.has_value() && *header.origin == "subagent";
    bus_->publish(SessionCreatedNotice{header.id, is_sub});
    for (const auto& ev_id : evicted) {
      bus_->publish(SessionDisposedNotice{ev_id});
    }
  }
  return loop;
}

std::shared_ptr<AgentLoop> SessionManager::findLiveSession(std::string_view session_id) const {
  std::scoped_lock lk(mu_);
  auto it = entries_.find(std::string(session_id));
  if (it != entries_.end()) return it->second.live_agent;
  return nullptr;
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
  if (live) return live->eventsSnapshot();
  return {};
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
  std::vector<std::string> evicted;
  {
    std::scoped_lock lk(mu_);
    evicted = enforceLruLocked();
  }
  if (bus_) {
    for (const auto& id : evicted) {
      bus_->publish(SessionDisposedNotice{id});
    }
  }
}

void SessionManager::touchLruLocked(const std::string& id) {
  lru_order_.remove(id);
  lru_order_.push_front(id);
}

std::vector<std::string> SessionManager::enforceLruLocked() {
  auto isEntryPinned = [](const ResidentSessionEntry& e) {
    if (e.pin_count > 0) return true;
    if (!e.live_agent) return false;
    return e.live_agent->status() != AgentStatus::Idle || e.live_agent->hasPendingTurnWork();
  };

  std::vector<std::string> evicted;
  size_t inactive_resident = 0;
  for (const auto& id : lru_order_) {
    auto it = entries_.find(id);
    if (it == entries_.end()) continue;
    const auto& e = it->second;
    if (!isEntryPinned(e) && (e.cold_log.has_value() || e.live_agent != nullptr)) {
      ++inactive_resident;
    }
  }

  for (auto rit = lru_order_.rbegin(); rit != lru_order_.rend() && inactive_resident > max_inactive_resident_; ++rit) {
    auto it = entries_.find(*rit);
    if (it == entries_.end()) continue;
    auto& e = it->second;
    if (isEntryPinned(e)) continue;
    if (e.cold_log.has_value() || e.live_agent != nullptr) {
      evicted.push_back(e.session_id);
      e.cold_log.reset();
      e.live_agent.reset();
      e.state = ResidencyState::MetadataOnly;
      --inactive_resident;
#if defined(_WIN32)
      _heapmin();
#endif
    }
  }
  return evicted;
}

}  // namespace dsh::agent
