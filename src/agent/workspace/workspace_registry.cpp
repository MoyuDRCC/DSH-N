#include "agent/workspace/workspace_registry.h"

#include "agent/agent_hooks.h"
#include "agent/session_manager.h"
#include "base/crypto.h"
#include "base/log.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "compat/session_store.h"

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <limits>
#include <thread>
#include <unordered_set>

namespace dsh::agent {
namespace {
}

std::string mainDirectoryOf(const Environment& env) {
  return env.resources.empty() ? std::string() : env.resources.front().path;
}

namespace {
Error regError(std::string code, std::string message, std::optional<std::string> path = std::nullopt) {
  return Error::make(ErrorDomain::Format, std::move(code), std::move(message), false, std::nullopt,
                     std::move(path));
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
// 默认工作区标题取请求目录的末段（保留 symlink 请求名，不取 canonical 目标名）
std::string requestedLeafTitle(std::string_view raw) {
  std::string text(raw);
#if defined(_WIN32)
  while (text.size() > 1 && (text.back() == '/' || text.back() == '\\')) text.pop_back();
#else
  while (text.size() > 1 && text.back() == '/') text.pop_back();
#endif
  const auto p = fsPath(text);
  const auto name = p.filename();
  return name.empty() ? text : utf8Path(name);
}
void emitHandlers(const std::vector<std::function<void(const DomainChange&)>>& handlers,
                  const DomainChange& change) {
  for (const auto& h : handlers) { try { if (h) h(change); } catch (...) {} }
}
// Windows 路径键：根（盘符或 UNC 共享）加归一化分段。安装目录比较只读字符串，不解析文件系统链接。
struct WinPathKey {
  std::wstring root;
  std::vector<std::wstring> parts;
};
bool parseWinPathKey(std::string_view raw, WinPathKey& out) {
  if (raw.empty()) return false;
  std::wstring s = utf::utf8ToWide(raw);
  for (auto& ch : s) ch = (ch == L'/') ? L'\\' : static_cast<wchar_t>(std::towlower(ch));
  // 剥离扩展/设备前缀，使 \\?\C:\dir、\\.\C:\dir、\\?\UNC\server\share\dir 与规范路径可比
  if (s.rfind(L"\\\\?\\unc\\", 0) == 0) s = L"\\\\" + s.substr(8);
  else if (s.rfind(L"\\\\?\\", 0) == 0 || s.rfind(L"\\\\.\\", 0) == 0) s = s.substr(4);
  out = {};
  size_t pos = 0; bool unc = false;
  if (s.size() >= 3 && s[1] == L':' && s[2] == L'\\' && std::iswalpha(s[0])) {
    out.root.assign(s, 0, 3); pos = 3;
  } else if (s.size() >= 2 && s[0] == L'\\' && s[1] == L'\\') {
    unc = true; pos = 2;
  } else return false;
  std::vector<std::wstring> segments;
  while (pos < s.size()) {
    while (pos < s.size() && s[pos] == L'\\') ++pos;
    if (pos >= s.size()) break;
    size_t end = s.find(L'\\', pos);
    if (end == std::wstring::npos) end = s.size();
    segments.emplace_back(s, pos, end - pos);
    pos = end;
  }
  if (unc) {
    if (segments.size() < 2) return false;
    out.root = L"\\\\" + segments[0] + L"\\" + segments[1] + L"\\";
    segments.erase(segments.begin(), segments.begin() + 2);
  }
  for (auto& segment : segments) {
    if (segment == L".") continue;
    if (segment == L"..") { if (!out.parts.empty()) out.parts.pop_back(); continue; }
    out.parts.push_back(std::move(segment));
  }
  return true;
}
}  // namespace

bool insideInstallationDirectory(std::string_view path, std::string_view installation_directory) {
  WinPathKey target, base;
  if (!parseWinPathKey(path, target) || !parseWinPathKey(installation_directory, base)) return false;
  if (target.root != base.root || target.parts.size() < base.parts.size()) return false;
  return std::equal(base.parts.begin(), base.parts.end(), target.parts.begin());
}

bool isValidInstallationDirectory(std::string_view directory) {
  if (directory.empty()) return true;
  std::wstring s = utf::utf8ToWide(directory);
  for (auto& ch : s) ch = (ch == L'/') ? L'\\' : static_cast<wchar_t>(std::towlower(ch));
  // 配置只接受盘符或 UNC 完全限定路径，拒绝相对路径、根相对路径与扩展/设备前缀写法
  if (s.rfind(L"\\\\?\\", 0) == 0 || s.rfind(L"\\\\.\\", 0) == 0) return false;
  if (s.size() >= 3 && s[1] == L':' && s[2] == L'\\' && std::iswalpha(s[0])) return true;
  WinPathKey key;
  return s.size() >= 2 && s[0] == L'\\' && s[1] == L'\\' && parseWinPathKey(directory, key);
}

WorkspaceRegistry::WorkspaceRegistry(std::filesystem::path dsh_home, std::filesystem::path storages_root,
                                     std::optional<std::string> installation_directory)
    : sessions_root_(dsh_home / "sessions"),
      store_(storages_root.empty() ? dsh_home / "storages" : storages_root),
      snap_(std::make_shared<WorkspaceRegistrySnapshot>()),
      installation_directory_(installation_directory.value_or(std::string{})) {
  if (!installation_directory_.empty() && !isValidInstallationDirectory(installation_directory_)) {
    installation_directory_error_ =
        "installation directory must be a fully qualified Windows path: '" + installation_directory_ + "'";
    DSH_LOG_ERROR("workspace", "invalid installation directory configuration rejected: " + installation_directory_);
    installation_directory_.clear();
  }
}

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
  if (!installation_directory_error_.empty())
    return regError("workspace/installation-directory-config-invalid", installation_directory_error_);
  compat::WorkspaceMigrationReport report;
  auto loaded = store_.load(&report);
  if (!loaded) return loaded.error();
  // 上游 initialized=false：用持久化会话按 canonical cwd 补齐历史工作区后原子置 initialized=true
  if (!loaded.value().initialized) {
    if (auto boot = bootstrapLocked(loaded.value()); !boot) return boot.error();
  }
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

Result<void> WorkspaceRegistry::bootstrapLocked(compat::WorkspaceSnapshot& snap) {
  compat::SessionStore sessions(sessions_root_);
  auto listed = sessions.listSessions();
  if (!listed) return listed.error();

  struct HeaderRef { std::string id; int64_t created_at_ms = 0; };
  struct Group { std::string path; std::vector<HeaderRef> headers; int64_t newest_ms = 0; };
  std::unordered_map<std::string, std::vector<HeaderRef>> groups_by_path;
  for (const auto& summary : listed.value()) {
    const auto& h = summary.header;
    if (h.id.empty() || !h.cwd.has_value() || h.cwd->empty()) continue;
    bool ok = false;
    const std::string canonical = canonicalDirOrError(*h.cwd, ok);
    if (!ok) continue;
    groups_by_path[canonical].push_back(HeaderRef{h.id, h.created_at_ms});
  }
  std::vector<Group> groups;
  groups.reserve(groups_by_path.size());
  for (auto& [path, headers] : groups_by_path) {
    std::sort(headers.begin(), headers.end(), [](const HeaderRef& a, const HeaderRef& b) {
      if (a.created_at_ms != b.created_at_ms) return a.created_at_ms > b.created_at_ms;
      return a.id < b.id;
    });
    const int64_t newest_ms = headers.front().created_at_ms;
    groups.push_back(Group{path, std::move(headers), newest_ms});
  }
  std::sort(groups.begin(), groups.end(), [](const Group& a, const Group& b) {
    if (a.newest_ms != b.newest_ms) return a.newest_ms > b.newest_ms;
    return a.path < b.path;
  });

  const std::vector<std::string> prior_ids = snap.workspace_ids;
  std::vector<std::string> table_ids;
  table_ids.reserve(snap.workspaces.size());
  for (const auto& id : prior_ids) {
    if (snap.workspaces.contains(id)) table_ids.push_back(id);
  }
  std::vector<std::string> orphan_ids;
  for (const auto& [id, _] : snap.workspaces) {
    if (std::find(table_ids.begin(), table_ids.end(), id) == table_ids.end()) orphan_ids.push_back(id);
  }
  std::sort(orphan_ids.begin(), orphan_ids.end());
  table_ids.insert(table_ids.end(), orphan_ids.begin(), orphan_ids.end());

  std::unordered_map<std::string, std::string> path_of;
  std::unordered_map<std::string, std::string> by_path;
  std::unordered_map<std::string, std::string> accounted;
  for (const auto& id : table_ids) {
    const auto wit = snap.workspaces.find(id);
    if (wit == snap.workspaces.end()) continue;
    const auto eit = snap.environments.find(wit->second.default_environment_id);
    if (eit == snap.environments.end() || eit->second.resources.empty()) continue;
    const std::string& main = eit->second.resources.front().path;
    path_of[id] = main;
    if (!by_path.contains(main)) by_path[main] = id;
    for (const auto& sid : wit->second.session_ids) accounted.emplace(sid, id);
  }

  for (const auto& group : groups) {
    const auto existing = by_path.find(group.path);
    if (existing != by_path.end()) {
      auto& rec = snap.workspaces.at(existing->second);
      std::vector<std::string> historical;
      std::unordered_set<std::string> historical_set;
      for (const auto& h : group.headers) {
        const auto owner = accounted.find(h.id);
        if (owner != accounted.end() && owner->second != existing->second) continue;
        if (historical_set.insert(h.id).second) historical.push_back(h.id);
      }
      if (historical.empty()) continue;
      std::vector<std::string> session_ids = historical;
      session_ids.reserve(historical.size() + rec.session_ids.size());
      for (const auto& sid : rec.session_ids) {
        if (!historical_set.contains(sid)) session_ids.push_back(sid);
      }
      if (session_ids != rec.session_ids) {
        rec.session_ids = std::move(session_ids);
        rec.updated_at_iso = nowIso();
        rec.updated_at_ms = compat::parseIso8601UtcMs(rec.updated_at_iso);
      }
      for (const auto& sid : historical) accounted[sid] = existing->second;
      continue;
    }

    std::vector<std::string> session_ids;
    for (const auto& h : group.headers) {
      if (!accounted.contains(h.id)) session_ids.push_back(h.id);
    }
    if (session_ids.empty()) continue;
    const std::string created = compat::formatIso8601Utc(group.newest_ms);
    const std::string ws_id = "ws-" + crypto::randomUuidV4();
    const std::string env_id = "env-" + crypto::randomUuidV4();
    compat::WorkspaceEnvironment env;
    env.id = env_id;
    env.resources.push_back(compat::DirectoryResource{"dir", group.path});
    env.created_at_iso = created;
    env.updated_at_iso = created;
    compat::WorkspaceRecord rec;
    rec.id = ws_id;
    rec.path = group.path;
    rec.title = defaultTitle(group.path);
    rec.default_environment_id = env_id;
    rec.session_ids = std::move(session_ids);
    rec.created_at_iso = created;
    rec.updated_at_iso = created;
    rec.created_at_ms = group.newest_ms;
    rec.updated_at_ms = group.newest_ms;
    snap.environments[env_id] = env;
    snap.workspaces[ws_id] = rec;
    path_of[ws_id] = group.path;
    by_path[group.path] = ws_id;
    for (const auto& sid : rec.session_ids) accounted[sid] = ws_id;
  }

  std::unordered_map<std::string, int64_t> group_rank;
  for (const auto& group : groups) group_rank[group.path] = group.newest_ms;
  std::unordered_map<std::string, size_t> prior_rank;
  for (size_t i = 0; i < prior_ids.size(); ++i) prior_rank[prior_ids[i]] = i;
  std::vector<std::string> ordered;
  ordered.reserve(snap.workspaces.size());
  for (const auto& [id, _] : snap.workspaces) ordered.push_back(id);
  auto rank_of = [&](const std::string& id) -> int64_t {
    const auto pit = path_of.find(id);
    if (pit != path_of.end()) {
      const auto git = group_rank.find(pit->second);
      if (git != group_rank.end()) return git->second;
    }
    const auto wit = snap.workspaces.find(id);
    return wit == snap.workspaces.end() ? 0 : compat::parseIso8601UtcMs(wit->second.created_at_iso);
  };
  std::sort(ordered.begin(), ordered.end(), [&](const std::string& a, const std::string& b) {
    const int64_t ra = rank_of(a), rb = rank_of(b);
    if (ra != rb) return ra > rb;
    const size_t pa = prior_rank.contains(a) ? prior_rank.at(a) : std::numeric_limits<size_t>::max();
    const size_t pb = prior_rank.contains(b) ? prior_rank.at(b) : std::numeric_limits<size_t>::max();
    if (pa != pb) return pa < pb;
    return a < b;
  });
  snap.workspace_ids = std::move(ordered);
  snap.initialized = true;
  if (auto wr = store_.save(snap); !wr) return wr.error();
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

Result<std::optional<Workspace>> WorkspaceRegistry::initializeDefault(std::optional<std::string> directory) {
  std::unique_lock<std::mutex> lk(mu_);
  if (!opened_) return regError("WORKSPACE_REGISTRY_NOT_OPENED", "workspace registry is not opened");
  // defaultWorkspaceId 是首次使用身份：存在时返回现有记录，记录已删除也不自动重建。
  if (snap_->default_workspace_id.has_value()) {
    const auto it = snap_->workspaces.find(*snap_->default_workspace_id);
    if (it == snap_->workspaces.end()) return std::optional<Workspace>{};
    return std::optional<Workspace>{filteredWorkspaceLocked(it->second)};
  }
  if (!snap_->ordered_workspace_ids.empty() || !snap_->workspaces.empty() ||
      !snap_->archived_session_ids.empty()) {
    return std::optional<Workspace>{};
  }
  if (session_manager_ && session_manager_->liveSessionCount() > 0) return std::optional<Workspace>{};

  auto session_history_empty = [&]() -> Result<bool> {
    if (session_store_) {
      auto listed = session_store_->listSessions();
      if (!listed) return listed.error();
      return listed.value().empty();
    }
    compat::SessionStore sessions(sessions_root_);
    auto listed = sessions.listSessions();
    if (!listed) return listed.error();
    return listed.value().empty();
  };
  auto history_before = session_history_empty();
  if (!history_before) return history_before.error();
  if (!history_before.value()) return std::optional<Workspace>{};

  std::string requested;
  if (directory.has_value()) {
    requested = *directory;
    if (requested.empty() || startsWith(requested, "ssh://")) {
      return regError("workspace/invalid-path", "default workspace path must be a local directory: '" + requested + "'");
    }
  } else {
    auto docs = compat::defaultWorkspaceDirectory();
    if (!docs.has_value()) {
      return Error::make(ErrorDomain::Io, "workspace/default-directory-unavailable",
                         "system Documents directory is unavailable for the default workspace");
    }
    requested = utf8Path(*docs);
  }
  const std::filesystem::path requested_path = fsPath(requested);
  if (!requested_path.is_absolute()) {
    return regError("workspace/invalid-path", "default workspace path must be fully qualified: '" + requested + "'");
  }
  std::error_code ec;
  std::filesystem::create_directories(requested_path, ec);
  if (ec) {
    return Error::make(ErrorDomain::Io, "workspace/default-directory-create-failed",
                       "cannot create default workspace directory '" + requested + "': " + ec.message());
  }
  // 建目录期间可能出现新会话；与上游一致，复查为空后才注册默认工作区。
  if (session_manager_ && session_manager_->liveSessionCount() > 0) return std::optional<Workspace>{};
  auto history_after = session_history_empty();
  if (!history_after) return history_after.error();
  if (!history_after.value()) return std::optional<Workspace>{};

  bool ok = false;
  const std::string canonical = canonicalDirOrError(requested, ok);
  if (!ok) {
    return regError("workspace/invalid-path", "default workspace path must be an existing directory: '" + requested + "'");
  }
  auto next = fromSnapshot(*snap_);
  Workspace w;
  w.id = "ws-" + crypto::randomUuidV4();
  w.title = requestedLeafTitle(utf8Path(requested_path.lexically_normal()));
  const std::string now = nowIso();
  w.created_at_iso = now;
  w.updated_at_iso = now;
  const std::string env_id = "env-" + crypto::randomUuidV4();
  w.default_environment_id = env_id;
  compat::WorkspaceEnvironment env;
  env.id = env_id;
  env.resources.push_back(compat::DirectoryResource{"dir", canonical});
  env.created_at_iso = now;
  env.updated_at_iso = now;
  compat::WorkspaceRecord rec;
  rec.id = w.id;
  rec.path = canonical;
  rec.title = w.title;
  rec.default_environment_id = env_id;
  rec.created_at_iso = now;
  rec.updated_at_iso = now;
  rec.created_at_ms = compat::parseIso8601UtcMs(now);
  rec.updated_at_ms = rec.created_at_ms;
  next.environments[env_id] = env;
  next.workspaces[w.id] = rec;
  next.initialized = true;
  next.workspace_ids.insert(next.workspace_ids.begin(), w.id);
  next.default_workspace_id = w.id;
  if (auto wr = store_.save(next); !wr) return wr.error();
  DomainChange change{"workspace", "add", w.id, env_id, "", 0};
  std::vector<Handler> handlers;
  publishLocked(next, change, handlers);
  lk.unlock();
  emitHandlers(handlers, change);
  return std::optional<Workspace>{w};
}

Result<Workspace> WorkspaceRegistry::create(std::string path, std::optional<std::string> title,
                                            bool accept_installation_directory) {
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
  // 配置非法时无法判定目标是否位于安装目录，fail-closed 拒绝新增本地工作区
  if (!installation_directory_error_.empty())
    return regError("workspace/installation-directory-config-invalid", installation_directory_error_);
  if (!accept_installation_directory && !installation_directory_.empty() &&
      insideInstallationDirectory(canonical, installation_directory_)) {
    return regError("workspace/installation-directory",
                    "\"" + canonical + "\" is inside the installation directory, which an application update replaces",
                    canonical);
  }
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

Result<Environment> WorkspaceRegistry::updateEnvironment(std::string env_id, std::vector<DirectoryResource> resources,
                                                        bool accept_installation_directory) {
  std::unique_lock<std::mutex> lk(mu_);
  if (!opened_) return regError("WORKSPACE_REGISTRY_NOT_OPENED", "workspace registry is not opened");
  auto next = fromSnapshot(*snap_);
  auto it = next.environments.find(env_id);
  if (it == next.environments.end()) return regError("environment-not-found", "environment '" + env_id + "' not found");
  if (resources.empty()) return regError("environment-resources-invalid", "environment resources must contain at least one directory");
  for (const auto& existing : it->second.resources) if (startsWith(existing.path, "ssh://"))
    return regError("environment-resources-invalid", "UNSUPPORTED: SSH workspace resource editing is not supported");
  std::unordered_set<std::string> existingPaths;
  for (const auto& existing : it->second.resources) {
    existingPaths.insert(existing.path);
    // 既有资源按规范化路径登记，避免以别名/相对写法重复传入已有目录时被误判为新增。
    if (!startsWith(existing.path, "ssh://")) {
      bool ok = false;
      const std::string canonical = canonicalDirOrError(existing.path, ok);
      if (ok) existingPaths.insert(canonical);
    }
  }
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
    if (!existingPaths.contains(resolvedPath)) {
      if (!installation_directory_error_.empty())
        return regError("workspace/installation-directory-config-invalid", installation_directory_error_);
      if (!accept_installation_directory && !installation_directory_.empty() &&
          insideInstallationDirectory(resolvedPath, installation_directory_)) {
        return regError("workspace/installation-directory",
                        "\"" + resolvedPath + "\" is inside the installation directory, which an application update replaces",
                        resolvedPath);
      }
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
  // 先在锁内拷贝安装目录配置，释放锁后再做文件系统检查，避免慢盘阻塞 UI 渲染路径的工作区查询。
  std::string installation_error;
  std::string installation_dir;
  {
    std::lock_guard<std::mutex> lk(mu_);
    installation_error = installation_directory_error_;
    installation_dir = installation_directory_;
  }
  if (!installation_error.empty())
    return regError("workspace/installation-directory-config-invalid", installation_error);
  ResourceCheck out;
  for (const auto& res : resources) {
    ResourceCheckItem item; item.path = res.path;
    const bool ssh = startsWith(res.path, "ssh://");
    if (!ssh && !installation_dir.empty()) {
      // 与 create/updateEnvironment 一致：先规范化本地目录再判守卫（解析符号链接/junction 与长路径前缀）
      std::string candidate = res.path;
      if (res.kind == "dir" && !res.path.empty()) {
        bool ok = false;
        std::string canonical = canonicalDirOrError(res.path, ok);
        if (ok) candidate = std::move(canonical);
      }
      if (insideInstallationDirectory(candidate, installation_dir))
        out.inside_installation_directory.push_back(res.path);
    }
    if (ssh) { item.local = false; item.available = true; out.items.push_back(item); continue; }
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

Result<void> WorkspaceRegistry::setInstallationDirectory(std::string directory) {
  std::lock_guard<std::mutex> lk(mu_);
  installation_directory_.clear();
  installation_directory_error_.clear();
  if (directory.empty()) return Result<void>::success();
  if (!isValidInstallationDirectory(directory)) {
    installation_directory_error_ =
        "installation directory must be a fully qualified Windows path: '" + directory + "'";
    DSH_LOG_ERROR("workspace", "invalid installation directory configuration rejected: " + directory);
    return regError("workspace/installation-directory-config-invalid", installation_directory_error_);
  }
  installation_directory_ = std::move(directory);
  return Result<void>::success();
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

void WorkspaceRegistry::bindSessionRuntime(std::shared_ptr<compat::SessionStore> store,
                                            std::shared_ptr<SessionManager> session_manager,
                                            std::shared_ptr<EventBus> bus) {
  std::lock_guard<std::mutex> lk(mu_);
  session_store_ = std::move(store);
  session_manager_ = std::move(session_manager);
  runtime_bus_ = std::move(bus);
}

Result<std::vector<std::string>> WorkspaceRegistry::deleteSession(const std::string& root_id) {
  // 删除串行执行，避免两次删除交错持有预留或并发改名同一会话目录。
  std::unique_lock<std::mutex> delete_lk(delete_mu_);
  std::shared_ptr<compat::SessionStore> store;
  std::shared_ptr<SessionManager> mgr;
  std::shared_ptr<EventBus> bus;
  {
    std::lock_guard<std::mutex> lk(mu_);
    store = session_store_;
    mgr = session_manager_;
    bus = runtime_bus_;
  }
  if (!store || !mgr || !bus) {
    return regError("WORKSPACE_SESSION_DELETE_UNSUPPORTED",
                    "Session deletion requires a bound session runtime");
  }
  if (root_id.empty()) return regError("WORKSPACE_UNKNOWN_SESSION", "Session id is empty");
  auto root_header = mgr->findKnownHeader(root_id);
  if (!root_header.has_value()) {
    return regError("WORKSPACE_UNKNOWN_SESSION", "Session not found: " + root_id);
  }
  // 子代理仍属于存活的创建者时不能单独删除，必须先删除父会话或其创建者已不存在。
  if (root_header->origin.has_value() && *root_header->origin == "subagent" &&
      root_header->parent_session.has_value() && !root_header->parent_session->empty() &&
      mgr->findKnownHeader(*root_header->parent_session).has_value()) {
    return regError("WORKSPACE_SESSION_DELETE_ORIGIN",
                    "Cannot delete a subagent session whose creator still exists: " + root_id);
  }
  auto listed = store->listSessions();
  if (!listed) return listed.error();
  std::vector<compat::SessionHeader> headers;
  headers.reserve(listed.value().size() + 1);
  bool root_stored = false;
  for (const auto& s : listed.value()) {
    headers.push_back(s.header);
    if (s.header.id == root_id) root_stored = true;
  }
  if (!root_stored) headers.push_back(*root_header);
  // 删除集：root 先，再沿 parentSession 广度优先收集 origin 为 subagent/side 的后代；普通 fork/rewind 不收。
  std::unordered_map<std::string, std::vector<std::string>> children;
  for (const auto& h : headers) {
    if (!h.parent_session.has_value() || h.parent_session->empty()) continue;
    if (!h.origin.has_value() || (*h.origin != "subagent" && *h.origin != "side")) continue;
    children[*h.parent_session].push_back(h.id);
  }
  std::vector<std::string> ids;
  std::unordered_set<std::string> seen;
  ids.push_back(root_id);
  seen.insert(root_id);
  for (size_t i = 0; i < ids.size(); ++i) {
    auto it = children.find(ids[i]);
    if (it == children.end()) continue;
    for (const auto& child : it->second) {
      if (seen.insert(child).second) ids.push_back(child);
    }
  }

  // 广播停止通知：会话管理器取消活跃 loop 并释放自身引用，日程服务停止指向它们的任务。
  bus->publish(WorkspaceSessionStopNotice{ids});

  // 逐个预留写占用；本进程占用可重试至 3000ms 截止，跨进程锁冲突立即失败。
  std::vector<compat::SessionDeletionReservation> reservations;
  reservations.reserve(ids.size());
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
  for (const auto& sid : ids) {
    for (;;) {
      auto res = store->reserveDeletion(sid);
      if (res) {
        reservations.push_back(std::move(res.value()));
        break;
      }
      const auto& err = res.error();
      if (err.code == "SESSION_ALREADY_OWNED" && err.retryable) {
        if (std::chrono::steady_clock::now() >= deadline) {
          return Error::make(ErrorDomain::LockContention, "WORKSPACE_SESSION_RELEASE_TIMEOUT",
                             "Timed out waiting for session to release: " + sid);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        continue;
      }
      return err;
    }
  }
  if (!store->findSessionById(root_id).has_value()) {
    return regError("WORKSPACE_UNKNOWN_SESSION", "Session not found: " + root_id);
  }

  // 逆序移除历史（后代优先）；首个失败即停止后续移除，已移走的仍从注册表清理。
  bool delete_failed = false;
  std::string delete_failure;
  for (size_t i = ids.size(); i-- > 0;) {
    auto res = reservations[i].deleteHistory();
    if (!res) {
      delete_failed = true;
      delete_failure = res.error().message;
      break;
    }
  }
  std::vector<std::string> gone;
  std::vector<std::string> remaining;
  for (const auto& sid : ids) {
    auto st = store->statSession(sid);
    if (st && !st.value().has_value()) {
      gone.push_back(sid);
    } else {
      remaining.push_back(sid);
    }
  }
  for (auto& res : reservations) res.release();
  reservations.clear();

  std::vector<Handler> handlers;
  DomainChange change;
  bool save_failed = false;
  std::string save_failure;
  if (!gone.empty()) {
    std::unique_lock<std::mutex> lk(mu_);
    auto next = fromSnapshot(*snap_);
    std::unordered_set<std::string> gone_set(gone.begin(), gone.end());
    bool changed = false;
    for (auto& [_, rec] : next.workspaces) {
      const auto before = rec.session_ids.size();
      rec.session_ids.erase(std::remove_if(rec.session_ids.begin(), rec.session_ids.end(),
                                           [&](const std::string& sid) { return gone_set.contains(sid); }),
                            rec.session_ids.end());
      if (rec.session_ids.size() != before) {
        changed = true;
        rec.updated_at_iso = nowIso();
        rec.updated_at_ms = compat::parseIso8601UtcMs(rec.updated_at_iso);
      }
    }
    auto erase_ids = [&](std::vector<std::string>& v) {
      const auto before = v.size();
      v.erase(std::remove_if(v.begin(), v.end(),
                             [&](const std::string& sid) { return gone_set.contains(sid); }),
              v.end());
      if (v.size() != before) changed = true;
    };
    erase_ids(next.archived_session_ids);
    erase_ids(next.pinned_session_ids);
    // 只有保存成功才把删除结果落到内存索引与快照；保存失败保留旧快照且不递增 revision。
    auto forget_gone = [&]() {
      for (const auto& sid : gone) known_session_ids_.erase(sid);
      projected_dirty_ = true;
    };
    if (changed) {
      if (auto wr = store_.save(next); !wr) {
        save_failed = true;
        save_failure = wr.error().message;
      } else {
        forget_gone();
        change = DomainChange{"sessions", "delete", "", "", gone.front(), 0};
        publishLocked(std::move(next), change, handlers);
      }
    } else {
      // 工作区/归档/置顶均未引用被删会话：不写盘、不发布快照、不递增 revision
      forget_gone();
    }
    lk.unlock();
    emitHandlers(handlers, change);
  }
  if (!gone.empty()) bus->publish(WorkspaceSessionDeletedNotice{gone});

  if (delete_failed || !remaining.empty() || save_failed) {
    std::string msg = "Session deletion incomplete";
    if (delete_failed && !delete_failure.empty()) msg += ": " + delete_failure;
    if (!remaining.empty()) {
      msg += " (remaining: ";
      for (size_t i = 0; i < remaining.size(); ++i) {
        if (i) msg += ", ";
        msg += remaining[i];
      }
      msg += ")";
    }
    if (save_failed) msg += "; workspace registry save failed: " + save_failure;
    return Error::make(ErrorDomain::Io, "WORKSPACE_SESSION_DELETE_FAILED", msg);
  }
  return ids;
}

}  // namespace dsh::agent
