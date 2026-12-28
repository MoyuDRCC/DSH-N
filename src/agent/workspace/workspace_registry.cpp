#include "agent/workspace/workspace_registry.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/session_store.h"

#include <algorithm>
#include <chrono>
#include <unordered_set>

namespace dsh::agent {
namespace {
}

std::string mainDirectoryOf(const Environment& env) {
  return env.resources.empty() ? std::string() : env.resources.front().path;
}

namespace {
Error regError(std::string code, std::string message) {
  return Error::make(ErrorDomain::Format, std::move(code), std::move(message));
}
std::string nowIso() {
  const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  return compat::formatIso8601Utc(ms);
}
bool startsWith(std::string_view s, std::string_view p) { return s.substr(0, p.size()) == p; }
std::filesystem::path fsPath(std::string_view utf8) {
  return std::filesystem::path(utf::utf8ToWide(utf8));
}
std::string utf8Path(const std::filesystem::path& p) {
#if defined(_WIN32)
  return utf::wideToUtf8(p.wstring());
#else
  return p.string();
#endif
}
void stripLongPrefix(std::wstring& s) {
#if defined(_WIN32)
  if (s.rfind(L"\\?\\UNC\\", 0) == 0) s = L"\\\\" + s.substr(8);
  else if (s.rfind(L"\\?\\", 0) == 0) s = s.substr(4);
#endif
}
std::string canonicalDirOrError(std::string_view raw, bool& ok) {
  ok = false;
  if (raw.empty() || startsWith(raw, "ssh://")) return std::string(raw);
  const std::filesystem::path p = fsPath(raw);
  std::error_code ec;
  if (!p.is_absolute()) return {};
  const auto cp = std::filesystem::canonical(p, ec);
  if (ec || !std::filesystem::is_directory(cp, ec) || ec) return {};
  std::wstring ws = cp.wstring(); stripLongPrefix(ws); ok = true;
#if defined(_WIN32)
  return utf::wideToUtf8(ws);
#else
  return utf8Path(cp);
#endif
}
std::string defaultTitle(std::string_view canonical) {
  if (startsWith(canonical, "ssh://")) {
    std::string s(canonical);
    while (s.size() > 6 && s.back() == '/') s.pop_back();
    const auto pos = s.find_last_of('/');
    if (pos != std::string::npos && pos > 5) return s.substr(pos + 1);
    return s;
  }
  auto p = fsPath(canonical);
  auto name = p.filename();
  if (!name.empty()) return utf8Path(name);
  return std::string(canonical);
}
void emitHandlers(const std::vector<std::function<void(const DomainChange&)>>& handlers,
                  const DomainChange& change) {
  for (const auto& h : handlers) { try { if (h) h(change); } catch (...) {} }
}
}  // namespace

WorkspaceRegistry::WorkspaceRegistry(std::filesystem::path dsh_home, std::filesystem::path storages_root)
    : sessions_root_(dsh_home / "sessions"),
      store_(storages_root.empty() ? dsh_home / "storages" : storages_root),
      snap_(std::make_shared<WorkspaceRegistrySnapshot>()) {}

Workspace to_workspace(const compat::WorkspaceRecord& w) {
  Workspace out; out.id = w.id; out.title = w.title; out.default_environment_id = w.default_environment_id;
  out.session_ids = w.session_ids; out.created_at_iso = w.created_at_iso; out.updated_at_iso = w.updated_at_iso;
  return out;
}
Environment to_environment(const compat::WorkspaceEnvironment& env) {
  Environment out; out.id = env.id; out.created_at_iso = env.created_at_iso; out.updated_at_iso = env.updated_at_iso;
  for (const auto& res : env.resources) out.resources.push_back(DirectoryResource{res.kind, res.path});
  return out;
}
WorkspaceRegistrySnapshot WorkspaceRegistry::toSnapshot(const compat::WorkspaceSnapshot& snap) {
  WorkspaceRegistrySnapshot out; out.initialized = snap.initialized; out.default_workspace_id = snap.default_workspace_id;
  out.ordered_workspace_ids = snap.workspace_ids; out.archived_session_ids = snap.archived_session_ids;
  out.pinned_session_ids = snap.pinned_session_ids;
  for (const auto& [id, w] : snap.workspaces) { out.workspaces.emplace(id, to_workspace(w)); }
  for (const auto& [id, env] : snap.environments) { out.environments.emplace(id, to_environment(env)); }
  return out;
}
compat::WorkspaceSnapshot WorkspaceRegistry::fromSnapshot(const WorkspaceRegistrySnapshot& snap) {
  compat::WorkspaceSnapshot out; out.initialized = snap.initialized; out.default_workspace_id = snap.default_workspace_id;
  out.workspace_ids = snap.ordered_workspace_ids; out.archived_session_ids = snap.archived_session_ids;
  out.pinned_session_ids = snap.pinned_session_ids;
  for (const auto& [id, w] : snap.workspaces) {
    compat::WorkspaceRecord rec; rec.id = w.id; rec.title = w.title; rec.default_environment_id = w.default_environment_id;
    rec.session_ids = w.session_ids; rec.created_at_iso = w.created_at_iso; rec.updated_at_iso = w.updated_at_iso;
    rec.created_at_ms = compat::parseIso8601UtcMs(w.created_at_iso); rec.updated_at_ms = compat::parseIso8601UtcMs(w.updated_at_iso);
    auto eit = snap.environments.find(w.default_environment_id);
    if (eit != snap.environments.end() && !eit->second.resources.empty()) rec.path = eit->second.resources.front().path;
    out.workspaces[id] = std::move(rec);
  }
  for (const auto& [id, env] : snap.environments) {
    compat::WorkspaceEnvironment e; e.id = env.id; e.created_at_iso = env.created_at_iso; e.updated_at_iso = env.updated_at_iso;
    for (const auto& res : env.resources) e.resources.push_back(compat::DirectoryResource{res.kind, res.path});
    out.environments[id] = std::move(e);
  }
  return out;
}

Result<void> WorkspaceRegistry::open() {
  std::lock_guard<std::mutex> lk(mu_);
  if (opened_) return Result<void>::success();
  compat::WorkspaceMigrationReport report;
  auto loaded = store_.load(&report);
  if (!loaded) return loaded.error();
  // 只核对 membership 引用的会话 header：指向已删除会话的 sessionId 不进入快照，写回时再裁剪。
  compat::SessionStore sessions(sessions_root_);
  known_session_ids_.clear();
  std::unordered_set<std::string> checked;
  for (const auto& [_, workspace] : loaded.value().workspaces) {
    for (const auto& sid : workspace.session_ids) {
      if (!checked.insert(sid).second) continue;
      if (sessions.findSessionById(sid).has_value()) known_session_ids_.insert(sid);
    }
  }
  auto next = std::make_shared<WorkspaceRegistrySnapshot>(toSnapshot(loaded.value()));
  next->revision = 0; report_ = std::move(report); snap_ = std::move(next);
  projected_snap_.reset(); projected_dirty_ = true;
  opened_ = true;
  return Result<void>::success();
}
bool WorkspaceRegistry::isOpen() const { std::lock_guard<std::mutex> lk(mu_); return opened_; }
compat::WorkspaceMigrationReport WorkspaceRegistry::migrationReport() const {
  std::lock_guard<std::mutex> lk(mu_); return report_;
}
std::shared_ptr<const WorkspaceRegistrySnapshot> WorkspaceRegistry::snapshot() const {
  std::lock_guard<std::mutex> lk(mu_);
  return projectedSnapshotLocked();
}
Workspace WorkspaceRegistry::filteredWorkspaceLocked(const Workspace& workspace) const {
  Workspace out = workspace;
  out.session_ids.erase(std::remove_if(out.session_ids.begin(), out.session_ids.end(),
                                       [&](const std::string& sid) { return !known_session_ids_.contains(sid); }),
                        out.session_ids.end());
  return out;
}
std::vector<Workspace> WorkspaceRegistry::startingInLocked(std::string_view canonical) const {
  std::vector<Workspace> out;
  for (const auto& id : snap_->ordered_workspace_ids) {
    auto it = snap_->workspaces.find(id);
    if (it == snap_->workspaces.end()) continue;
    auto eit = snap_->environments.find(it->second.default_environment_id);
    if (eit == snap_->environments.end() || eit->second.resources.empty()) continue;
    if (eit->second.resources.front().path == canonical) out.push_back(filteredWorkspaceLocked(it->second));
  }
  return out;
}
std::shared_ptr<const WorkspaceRegistrySnapshot> WorkspaceRegistry::projectedSnapshotLocked() const {
  if (projected_snap_ && !projected_dirty_) return projected_snap_;
  auto out = std::make_shared<WorkspaceRegistrySnapshot>(*snap_);
  for (auto& [_, workspace] : out->workspaces) {
    workspace.session_ids.erase(std::remove_if(workspace.session_ids.begin(), workspace.session_ids.end(),
                                               [&](const std::string& sid) { return !known_session_ids_.contains(sid); }),
                                workspace.session_ids.end());
  }
  projected_snap_ = out;
  projected_dirty_ = false;
  return projected_snap_;
}
void WorkspaceRegistry::pruneUnknownSessionsLocked(compat::WorkspaceRecord& record) const {
  record.session_ids.erase(std::remove_if(record.session_ids.begin(), record.session_ids.end(),
                                          [&](const std::string& sid) { return !known_session_ids_.contains(sid); }),
                           record.session_ids.end());
}
dsh::Subscription WorkspaceRegistry::subscribe(std::function<void(const DomainChange&)> handler) {
  std::lock_guard<std::mutex> lk(mu_);
  const uint64_t id = next_subscription_id_++;
  handlers_.emplace(id, std::move(handler));
  return dsh::Subscription([this, id]() {
    std::lock_guard<std::mutex> lk2(mu_); handlers_.erase(id);
  });
}
std::vector<WorkspaceRegistry::Handler> WorkspaceRegistry::takeHandlersLocked() const {
  std::vector<Handler> out; out.reserve(handlers_.size());
  for (const auto& [_, h] : handlers_) if (h) out.push_back(h);
  return out;
}
void WorkspaceRegistry::publishLocked(compat::WorkspaceSnapshot next, DomainChange& change,
                                      std::vector<Handler>& handlers) {
  auto published = std::make_shared<WorkspaceRegistrySnapshot>(toSnapshot(next));
  published->revision = snap_->revision + 1;
  change.revision = published->revision;
  snap_ = std::move(published);
  projected_dirty_ = true;
  handlers = takeHandlersLocked();
}

Result<Workspace> WorkspaceRegistry::create(std::string path, std::optional<std::string> title) {
  std::unique_lock<std::mutex> lk(mu_);
  if (!opened_) return regError("WORKSPACE_REGISTRY_NOT_OPENED", "workspace registry is not opened");
  std::string canonical;
  if (startsWith(path, "ssh://")) {
    if (path.size() <= 6) return regError("workspace/invalid-path", "invalid workspace path: '" + path + "'");
    canonical = path;
  } else {
    bool ok = false; canonical = canonicalDirOrError(path, ok);
    if (!ok) return regError("workspace/invalid-path", "workspace path must be a fully qualified existing local directory: '" + path + "'");
  }
  // rc.1：同主目录已有工作区时直接返回注册表顺序中的首个，不写盘也不改标题。
  auto existing = startingInLocked(canonical);
  if (!existing.empty()) return existing.front();
  auto next = fromSnapshot(*snap_);
  Workspace w; w.id = "ws-" + crypto::randomUuidV4();
  w.title = title.has_value() ? *title : defaultTitle(canonical);
  const std::string now = nowIso(); w.created_at_iso = now; w.updated_at_iso = now;
  const std::string envId = "env-" + crypto::randomUuidV4();
  w.default_environment_id = envId;
  compat::WorkspaceEnvironment env; env.id = envId;
  env.resources.push_back(compat::DirectoryResource{"dir", canonical});
  env.created_at_iso = now; env.updated_at_iso = now;
  compat::WorkspaceRecord rec; rec.id = w.id; rec.path = canonical; rec.title = w.title;
  rec.default_environment_id = envId; rec.created_at_iso = now; rec.updated_at_iso = now;
  rec.created_at_ms = compat::parseIso8601UtcMs(now); rec.updated_at_ms = rec.created_at_ms;
  next.environments[envId] = env; next.workspaces[w.id] = rec;
  next.initialized = true; next.workspace_ids.insert(next.workspace_ids.begin(), w.id);
  if (!next.default_workspace_id.has_value() || next.default_workspace_id->empty()) next.default_workspace_id = w.id;
  if (auto wr = store_.save(next); !wr) return wr.error();
  DomainChange change{"workspace", "add", w.id, envId, "", 0};
  std::vector<Handler> handlers; publishLocked(next, change, handlers);
  lk.unlock(); emitHandlers(handlers, change); return w;
}

Result<void> WorkspaceRegistry::rename(std::string workspace_id, std::string title) {
  std::unique_lock<std::mutex> lk(mu_);
  if (!opened_) return regError("WORKSPACE_REGISTRY_NOT_OPENED", "workspace registry is not opened");
  auto next = fromSnapshot(*snap_);
  auto it = next.workspaces.find(workspace_id);
  if (it == next.workspaces.end()) return regError("workspace-not-found", "workspace '" + workspace_id + "' not found");
  pruneUnknownSessionsLocked(it->second);
  it->second.title = std::move(title); it->second.updated_at_iso = nowIso();
  it->second.updated_at_ms = compat::parseIso8601UtcMs(it->second.updated_at_iso);
  if (auto wr = store_.save(next); !wr) return wr.error();
  DomainChange change{"workspace", "update", workspace_id, it->second.default_environment_id, "", 0};
  std::vector<Handler> handlers; publishLocked(next, change, handlers);
  lk.unlock(); emitHandlers(handlers, change); return Result<void>::success();
}

Result<void> WorkspaceRegistry::remove(std::string workspace_id) {
  std::unique_lock<std::mutex> lk(mu_);
  if (!opened_) return regError("WORKSPACE_REGISTRY_NOT_OPENED", "workspace registry is not opened");
  auto next = fromSnapshot(*snap_);
  auto it = next.workspaces.find(workspace_id);
  if (it == next.workspaces.end()) return regError("workspace-not-found", "workspace '" + workspace_id + "' not found");
  const std::string envId = it->second.default_environment_id;
  next.workspaces.erase(it);
  next.workspace_ids.erase(std::remove(next.workspace_ids.begin(), next.workspace_ids.end(), workspace_id), next.workspace_ids.end());
  next.environments.erase(envId);
  next.initialized = true;
  if (auto wr = store_.save(next); !wr) return wr.error();
  DomainChange change{"workspace", "remove", workspace_id, envId, "", 0};
  std::vector<Handler> handlers; publishLocked(next, change, handlers);
  lk.unlock(); emitHandlers(handlers, change); return Result<void>::success();
}

Result<void> WorkspaceRegistry::reorder(std::string workspace_id, std::optional<std::string> before_id) {
  std::unique_lock<std::mutex> lk(mu_);
  if (!opened_) return regError("WORKSPACE_REGISTRY_NOT_OPENED", "workspace registry is not opened");
  auto next = fromSnapshot(*snap_);
  auto src = std::find(next.workspace_ids.begin(), next.workspace_ids.end(), workspace_id);
  if (src == next.workspace_ids.end()) return regError("workspace-not-found", "cannot reorder unknown workspace '" + workspace_id + "'");
  if (before_id.has_value() && *before_id == workspace_id) return Result<void>::success();
  if (before_id.has_value()) {
    auto anchor = std::find(next.workspace_ids.begin(), next.workspace_ids.end(), *before_id);
    if (anchor == next.workspace_ids.end()) return regError("workspace-not-found", "cannot reorder: anchor workspace '" + *before_id + "' not found");
  }
  next.workspace_ids.erase(src);
  if (before_id.has_value()) {
    auto anchor = std::find(next.workspace_ids.begin(), next.workspace_ids.end(), *before_id);
    next.workspace_ids.insert(anchor, workspace_id);
  } else {
    next.workspace_ids.push_back(workspace_id);
  }
  if (next.workspace_ids == snap_->ordered_workspace_ids) return Result<void>::success();
  if (auto wr = store_.save(next); !wr) return wr.error();
  DomainChange change{"workspace", "update", workspace_id, "", "", 0};
  std::vector<Handler> handlers; publishLocked(next, change, handlers);
  lk.unlock(); emitHandlers(handlers, change); return Result<void>::success();
}

Result<void> WorkspaceRegistry::attachSession(std::string workspace_id, std::string session_id,
                                              std::optional<std::string> before_id) {
  std::unique_lock<std::mutex> lk(mu_);
  if (!opened_) return regError("WORKSPACE_REGISTRY_NOT_OPENED", "workspace registry is not opened");
  if (session_id.empty()) return regError("workspace/invalid-session", "session id must not be empty");
  auto next = fromSnapshot(*snap_);
  auto target = next.workspaces.find(workspace_id);
  if (target == next.workspaces.end()) return regError("workspace-not-found", "workspace '" + workspace_id + "' not found");
  for (const auto& [wid, w] : next.workspaces) {
    if (wid == workspace_id) continue;
    if (std::find(w.session_ids.begin(), w.session_ids.end(), session_id) != w.session_ids.end())
      return regError("session-owned", "session '" + session_id + "' already belongs to workspace '" + wid + "'");
  }
  // 新 attach 的会话进入 header 索引；目标记录顺带裁剪已失效的旧 sessionId。
  const bool newly_known = known_session_ids_.insert(session_id).second;
  if (newly_known) projected_dirty_ = true;
  // 落盘失败时撤回本次索引登记，避免快照提前暴露尚未成功归属的会话
  auto rollback_known = [&]() {
    if (newly_known) {
      known_session_ids_.erase(session_id);
      projected_dirty_ = true;
    }
  };
  auto& sids = target->second.session_ids;
  const size_t before_prune = sids.size();
  pruneUnknownSessionsLocked(target->second);
  const bool pruned = sids.size() != before_prune;
  if (std::find(sids.begin(), sids.end(), session_id) != sids.end()) {
    if (!pruned) return Result<void>::success();
    target->second.updated_at_iso = nowIso();
    target->second.updated_at_ms = compat::parseIso8601UtcMs(target->second.updated_at_iso);
    if (auto wr = store_.save(next); !wr) { rollback_known(); return wr.error(); }
    DomainChange change{"sessions", "update", workspace_id, target->second.default_environment_id, session_id, 0};
    std::vector<Handler> handlers; publishLocked(next, change, handlers);
    lk.unlock(); emitHandlers(handlers, change); return Result<void>::success();
  }
  auto pos = sids.begin();
  if (before_id.has_value()) {
    auto anchor = std::find(sids.begin(), sids.end(), *before_id);
    if (anchor != sids.end()) pos = anchor;
  }
  sids.insert(pos, session_id);
  target->second.updated_at_iso = nowIso(); target->second.updated_at_ms = compat::parseIso8601UtcMs(target->second.updated_at_iso);
  if (auto wr = store_.save(next); !wr) { rollback_known(); return wr.error(); }
  DomainChange change{"sessions", "attach", workspace_id, target->second.default_environment_id, session_id, 0};
  std::vector<Handler> handlers; publishLocked(next, change, handlers);
  lk.unlock(); emitHandlers(handlers, change); return Result<void>::success();
}

Result<Environment> WorkspaceRegistry::updateEnvironment(std::string env_id, std::vector<DirectoryResource> resources) {
  std::unique_lock<std::mutex> lk(mu_);
  if (!opened_) return regError("WORKSPACE_REGISTRY_NOT_OPENED", "workspace registry is not opened");
  auto next = fromSnapshot(*snap_);
  auto it = next.environments.find(env_id);
  if (it == next.environments.end()) return regError("environment-not-found", "environment '" + env_id + "' not found");
  if (resources.empty()) return regError("environment-resources-invalid", "environment resources must contain at least one directory");
  for (const auto& existing : it->second.resources) if (startsWith(existing.path, "ssh://"))
    return regError("environment-resources-invalid", "UNSUPPORTED: SSH workspace resource editing is not supported");
  std::unordered_set<std::string> existingPaths;
  for (const auto& existing : it->second.resources) existingPaths.insert(existing.path);
  std::vector<compat::DirectoryResource> resolved;
  std::unordered_set<std::string> seen;
  for (const auto& req : resources) {
    if (req.kind != "dir") return regError("environment-resources-invalid", "resource kind must be dir: '" + req.kind + "'");
    if (req.path.empty()) return regError("environment-resources-invalid", "resource path must not be empty");
    if (startsWith(req.path, "ssh://"))
      return regError("environment-resources-invalid", "UNSUPPORTED: SSH workspace resource editing is not supported");
    std::string resolvedPath = req.path;
    if (!existingPaths.contains(req.path)) {
      bool ok = false; resolvedPath = canonicalDirOrError(req.path, ok);
      if (!ok) return regError("environment-resources-invalid", "new environment directory does not resolve to an existing directory: '" + req.path + "'");
    }
    if (!seen.insert(resolvedPath).second)
      return regError("environment-resources-invalid", "environment resources repeat directory '" + resolvedPath + "'");
    resolved.push_back(compat::DirectoryResource{"dir", resolvedPath});
  }
  auto& env = it->second;
  env.resources = resolved; env.updated_at_iso = nowIso();
  for (auto& [wid, w] : next.workspaces) if (w.default_environment_id == env_id) w.path = env.resources.front().path;
  if (auto wr = store_.save(next); !wr) return wr.error();
  const Environment envOut = to_environment(env);
  DomainChange change{"environment", "update", "", env_id, "", 0};
  std::vector<Handler> handlers; publishLocked(next, change, handlers);
  lk.unlock(); emitHandlers(handlers, change); return envOut;
}

Result<ResourceCheck> WorkspaceRegistry::checkResources(const std::vector<DirectoryResource>& resources) {
  ResourceCheck out;
  for (const auto& res : resources) {
    ResourceCheckItem item; item.path = res.path;
    if (startsWith(res.path, "ssh://")) { item.local = false; item.available = true; out.items.push_back(item); continue; }
    bool available = false; std::error_code ec;
    if (res.kind == "dir" && !res.path.empty()) {
      const auto p = fsPath(res.path);
      if (p.is_absolute()) {
        const auto st = std::filesystem::status(p, ec);
        available = !ec && std::filesystem::exists(st) && std::filesystem::is_directory(st);
      }
    }
    item.local = true; item.available = available; out.items.push_back(item);
    if (!available) out.unavailable.push_back(res.path);
  }
  return out;
}

compat::WorkspaceSnapshot WorkspaceRegistry::compatSnapshot() const {
  std::lock_guard<std::mutex> lk(mu_);
  return fromSnapshot(*projectedSnapshotLocked());
}

Result<void> WorkspaceRegistry::detachSession(std::string workspace_id, std::string session_id) {
  std::unique_lock<std::mutex> lk(mu_);
  if (!opened_) return regError("WORKSPACE_REGISTRY_NOT_OPENED", "workspace registry is not opened");
  if (session_id.empty()) return Result<void>::success();
  auto next = fromSnapshot(*snap_);
  bool changed = false;
  for (auto& [id, w] : next.workspaces) {
    if (!workspace_id.empty() && id != workspace_id) continue;
    const auto before = w.session_ids;
    pruneUnknownSessionsLocked(w);
    w.session_ids.erase(std::remove(w.session_ids.begin(), w.session_ids.end(), session_id), w.session_ids.end());
    if (w.session_ids != before) {
      changed = true; w.updated_at_iso = nowIso(); w.updated_at_ms = compat::parseIso8601UtcMs(w.updated_at_iso);
    }
  }
  if (!changed) return Result<void>::success();
  if (auto wr = store_.save(next); !wr) return wr.error();
  DomainChange change{"sessions", "detach", workspace_id, "", session_id, 0};
  std::vector<Handler> handlers; publishLocked(next, change, handlers);
  lk.unlock(); emitHandlers(handlers, change); return Result<void>::success();
}

Result<void> WorkspaceRegistry::setSessionsArchived(const std::vector<std::string>& session_ids, bool archived) {
  std::unique_lock<std::mutex> lk(mu_);
  if (!opened_) return regError("WORKSPACE_REGISTRY_NOT_OPENED", "workspace registry is not opened");
  if (session_ids.empty()) return Result<void>::success();
  auto next = fromSnapshot(*snap_);
  bool changed = false;
  if (archived) {
    std::unordered_set<std::string> present(next.archived_session_ids.begin(), next.archived_session_ids.end());
    for (const auto& sid : session_ids) if (present.insert(sid).second) { next.archived_session_ids.push_back(sid); changed = true; }
    auto pinBefore = next.pinned_session_ids.size();
    std::unordered_set<std::string> targets(session_ids.begin(), session_ids.end());
    next.pinned_session_ids.erase(std::remove_if(next.pinned_session_ids.begin(), next.pinned_session_ids.end(),
        [&](const std::string& s) { return targets.contains(s); }), next.pinned_session_ids.end());
    if (next.pinned_session_ids.size() != pinBefore) changed = true;
  } else {
    auto before = next.archived_session_ids.size();
    std::unordered_set<std::string> targets(session_ids.begin(), session_ids.end());
    next.archived_session_ids.erase(std::remove_if(next.archived_session_ids.begin(), next.archived_session_ids.end(),
        [&](const std::string& s) { return targets.contains(s); }), next.archived_session_ids.end());
    if (next.archived_session_ids.size() != before) changed = true;
  }
  if (!changed) return Result<void>::success();
  if (auto wr = store_.save(next); !wr) return wr.error();
  DomainChange change{"sessions", archived ? "archive" : "unarchive", "", "", session_ids.front(), 0};
  std::vector<Handler> handlers; publishLocked(next, change, handlers);
  lk.unlock(); emitHandlers(handlers, change); return Result<void>::success();
}

Result<void> WorkspaceRegistry::setSessionPinned(std::string session_id, bool pinned) {
  std::unique_lock<std::mutex> lk(mu_);
  if (!opened_) return regError("WORKSPACE_REGISTRY_NOT_OPENED", "workspace registry is not opened");
  if (session_id.empty()) return Result<void>::success();
  auto next = fromSnapshot(*snap_);
  const bool already_pinned = std::find(next.pinned_session_ids.begin(), next.pinned_session_ids.end(), session_id) != next.pinned_session_ids.end();
  if (pinned) {
    if (already_pinned) return Result<void>::success();  // 幂等：不写盘、不重排、不递增 revision
    if (std::find(next.archived_session_ids.begin(), next.archived_session_ids.end(), session_id) != next.archived_session_ids.end())
      return Error::make(ErrorDomain::Format, "WorkspaceArchivedSessionPinError",
                         "cannot pin session '" + session_id + "': the session is archived");
    next.pinned_session_ids.insert(next.pinned_session_ids.begin(), session_id);  // 最新置顶者在前
  } else {
    if (!already_pinned) return Result<void>::success();  // 已不在 pin 集：no-op
    next.pinned_session_ids.erase(std::remove(next.pinned_session_ids.begin(), next.pinned_session_ids.end(), session_id),
                                  next.pinned_session_ids.end());
  }
  if (auto wr = store_.save(next); !wr) return wr.error();
  DomainChange change{"sessions", pinned ? "pin" : "unpin", "", "", session_id, 0};
  std::vector<Handler> handlers; publishLocked(next, change, handlers);
  lk.unlock(); emitHandlers(handlers, change); return Result<void>::success();
}

std::optional<Workspace> WorkspaceRegistry::resolveBySession(std::string_view session_id) const {
  std::lock_guard<std::mutex> lk(mu_);
  for (const auto& id : snap_->ordered_workspace_ids) {
    auto it = snap_->workspaces.find(id);
    if (it == snap_->workspaces.end()) continue;
    if (std::find(it->second.session_ids.begin(), it->second.session_ids.end(), std::string(session_id)) != it->second.session_ids.end())
      return filteredWorkspaceLocked(it->second);
  }
  return std::nullopt;
}
std::optional<Workspace> WorkspaceRegistry::resolveByPath(std::string_view path) const {
  std::lock_guard<std::mutex> lk(mu_);
  if (path.empty()) return std::nullopt;
  std::unordered_set<std::string> candidates{std::string(path)};
  if (!startsWith(path, "ssh://")) {
    bool ok = false; std::string canon = canonicalDirOrError(path, ok);
    if (ok) candidates.insert(canon);
  }
  for (const auto& id : snap_->ordered_workspace_ids) {
    auto it = snap_->workspaces.find(id);
    if (it == snap_->workspaces.end()) continue;
    auto eit = snap_->environments.find(it->second.default_environment_id);
    if (eit == snap_->environments.end() || eit->second.resources.empty()) continue;
    const std::string& main = eit->second.resources.front().path;
    if (candidates.contains(main)) return filteredWorkspaceLocked(it->second);
    bool ok = false; std::string canonMain = canonicalDirOrError(main, ok);
    if (ok && candidates.contains(canonMain)) return filteredWorkspaceLocked(it->second);
  }
  return std::nullopt;
}
std::vector<Workspace> WorkspaceRegistry::findByMainDirectory(std::string_view path) const {
  std::lock_guard<std::mutex> lk(mu_);
  if (!opened_ || path.empty()) return {};
  std::string canonical;
  if (startsWith(path, "ssh://")) {
    canonical = std::string(path);
  } else {
    bool ok = false;
    canonical = canonicalDirOrError(path, ok);
    if (!ok) return {};
  }
  return startingInLocked(canonical);
}
std::optional<Environment> WorkspaceRegistry::environment(std::string_view env_id) const {
  std::lock_guard<std::mutex> lk(mu_);
  auto it = snap_->environments.find(std::string(env_id));
  if (it == snap_->environments.end()) return std::nullopt;
  return it->second;
}

}  // namespace dsh::agent
