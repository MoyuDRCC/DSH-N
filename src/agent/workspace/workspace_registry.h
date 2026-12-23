#pragma once

#include "base/event_bus.h"
#include "base/result.h"
#include "compat/storage_json.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::agent {

struct DirectoryResource { std::string kind = "dir"; std::string path; };
struct Environment {
  std::string id;
  std::vector<DirectoryResource> resources;
  std::string created_at_iso;
  std::string updated_at_iso;
};
struct Workspace {
  std::string id;
  std::string title;
  std::string default_environment_id;
  std::vector<std::string> session_ids;
  std::string created_at_iso;
  std::string updated_at_iso;
};

struct WorkspaceRegistrySnapshot {
  uint64_t revision = 0;
  bool initialized = false;
  std::optional<std::string> default_workspace_id;
  std::vector<std::string> ordered_workspace_ids;
  std::vector<std::string> archived_session_ids;
  std::vector<std::string> pinned_session_ids;
  std::unordered_map<std::string, Workspace> workspaces;
  std::unordered_map<std::string, Environment> environments;
};

struct ResourceCheckItem { std::string path; bool local = true; bool available = true; };
struct ResourceCheck {
  std::vector<ResourceCheckItem> items;
  std::vector<std::string> unavailable;
  bool allAvailable() const { return unavailable.empty(); }
};

struct DomainChange {
  std::string kind;       // workspace / environment / sessions
  std::string action;     // add / update / remove / attach
  std::string workspace_id;
  std::string environment_id;
  std::string session_id;
  uint64_t revision = 0;
};

// Host 级 workspace v3 唯一修改入口；所有写串行化，保存成功后才发布快照并递增 revision。
class WorkspaceRegistry {
 public:
  explicit WorkspaceRegistry(std::filesystem::path dsh_home, std::filesystem::path storages_root = {});

  Result<void> open();
  Result<void> start() { return open(); }
  bool isOpen() const;
  compat::WorkspaceMigrationReport migrationReport() const;

  std::shared_ptr<const WorkspaceRegistrySnapshot> snapshot() const;
  compat::WorkspaceSnapshot compatSnapshot() const;
  dsh::Subscription subscribe(std::function<void(const DomainChange&)> handler);

  Result<Workspace> create(std::string path, std::optional<std::string> title = std::nullopt);
  Result<void> rename(std::string workspace_id, std::string title);
  Result<void> remove(std::string workspace_id);
  Result<void> reorder(std::string workspace_id, std::optional<std::string> before_id);
  Result<void> reorderWorkspace(std::string workspace_id, std::optional<std::string> before_id) {
    return reorder(std::move(workspace_id), std::move(before_id));
  }
  Result<void> attachSession(std::string workspace_id, std::string session_id,
                             std::optional<std::string> before_id = std::nullopt);
  Result<void> detachSession(std::string workspace_id, std::string session_id);
  Result<void> setSessionsArchived(const std::vector<std::string>& session_ids, bool archived);
  Result<void> setSessionPinned(std::string session_id, bool pinned);
  Result<Environment> updateEnvironment(std::string env_id, std::vector<DirectoryResource> resources);
  Result<ResourceCheck> checkResources(const std::vector<DirectoryResource>& resources);

  std::optional<Workspace> resolveBySession(std::string_view session_id) const;
  std::optional<Workspace> resolveByPath(std::string_view path) const;
  std::optional<Environment> environment(std::string_view env_id) const;

 private:
  using Handler = std::function<void(const DomainChange&)>;
  std::vector<Handler> takeHandlersLocked() const;
  void publishLocked(compat::WorkspaceSnapshot next, DomainChange& change, std::vector<Handler>& handlers);
  static compat::WorkspaceSnapshot fromSnapshot(const WorkspaceRegistrySnapshot& snap);
  static WorkspaceRegistrySnapshot toSnapshot(const compat::WorkspaceSnapshot& snap);

  mutable std::mutex mu_;
  compat::WorkspaceStore store_;
  bool opened_ = false;
  compat::WorkspaceMigrationReport report_;
  std::shared_ptr<const WorkspaceRegistrySnapshot> snap_;
  uint64_t next_subscription_id_ = 1;
  std::unordered_map<uint64_t, Handler> handlers_;
};

std::string mainDirectoryOf(const Environment& env);

}  // namespace dsh::agent
