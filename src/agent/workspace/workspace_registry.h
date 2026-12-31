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
#include <unordered_set>
#include <vector>

namespace dsh::compat { class SessionStore; }

namespace dsh::agent {

class SessionManager;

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
  std::vector<std::string> inside_installation_directory;
  bool allAvailable() const { return unavailable.empty(); }
};

// 安装目录判断：按 Windows 路径规则比较（大小写不敏感、按路径分段、不读文件系统也不解析链接）
bool insideInstallationDirectory(std::string_view path, std::string_view installation_directory);
// 安装目录配置校验：空串表示未配置；非空必须是 Windows 完全限定路径（盘符或 UNC，不含 \\?\ 或 \\.\ 前缀）
bool isValidInstallationDirectory(std::string_view directory);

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
  explicit WorkspaceRegistry(std::filesystem::path dsh_home, std::filesystem::path storages_root = {},
                             std::optional<std::string> installation_directory = std::nullopt);

  Result<void> open();
  Result<void> start() { return open(); }
  bool isOpen() const;
  compat::WorkspaceMigrationReport migrationReport() const;

  std::shared_ptr<const WorkspaceRegistrySnapshot> snapshot() const;
  compat::WorkspaceSnapshot compatSnapshot() const;
  dsh::Subscription subscribe(std::function<void(const DomainChange&)> handler);

  // 上游首启语义：工作区、归档与持久化/活跃会话均为空时创建默认工作区（nullopt 用平台默认目录）
  Result<std::optional<Workspace>> initializeDefault(std::optional<std::string> directory = std::nullopt);
  Result<Workspace> create(std::string path, std::optional<std::string> title = std::nullopt,
                           bool accept_installation_directory = false);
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
  Result<Environment> updateEnvironment(std::string env_id, std::vector<DirectoryResource> resources,
                                         bool accept_installation_directory = false);
  Result<ResourceCheck> checkResources(const std::vector<DirectoryResource>& resources);
  // 配置应用更新会整体替换的安装目录；空串表示未配置（非 Windows 安装版 / 开发构建）。
  // 非法配置返回错误并使守卫对新增本地目录 fail-closed（拒绝），直到重新配置有效目录。
  Result<void> setInstallationDirectory(std::string directory);

  // 绑定会话运行时（会话存储、会话管理器、事件总线），供永久删除编排使用。
  void bindSessionRuntime(std::shared_ptr<compat::SessionStore> store,
                          std::shared_ptr<SessionManager> session_manager,
                          std::shared_ptr<EventBus> bus);
  // 永久删除一个会话及其 subagent/side 后代：先停止、预留写占用，再移除历史与注册表引用。
  Result<std::vector<std::string>> deleteSession(const std::string& root_id);

  std::optional<Workspace> resolveBySession(std::string_view session_id) const;
  std::optional<Workspace> resolveByPath(std::string_view path) const;
  std::vector<Workspace> findByMainDirectory(std::string_view path) const;
  std::optional<Environment> environment(std::string_view env_id) const;

 private:
  using Handler = std::function<void(const DomainChange&)>;
  std::vector<Handler> takeHandlersLocked() const;
  void publishLocked(compat::WorkspaceSnapshot next, DomainChange& change, std::vector<Handler>& handlers);
  static compat::WorkspaceSnapshot fromSnapshot(const WorkspaceRegistrySnapshot& snap);
  static WorkspaceRegistrySnapshot toSnapshot(const compat::WorkspaceSnapshot& snap);
  std::vector<Workspace> startingInLocked(std::string_view canonical) const;
  Workspace filteredWorkspaceLocked(const Workspace& workspace) const;
  std::shared_ptr<const WorkspaceRegistrySnapshot> projectedSnapshotLocked() const;
  void pruneUnknownSessionsLocked(compat::WorkspaceRecord& record) const;
  Result<void> bootstrapLocked(compat::WorkspaceSnapshot& snap);

  mutable std::mutex mu_;
  std::filesystem::path sessions_root_;
  compat::WorkspaceStore store_;
  bool opened_ = false;
  compat::WorkspaceMigrationReport report_;
  std::shared_ptr<const WorkspaceRegistrySnapshot> snap_;
  mutable std::shared_ptr<const WorkspaceRegistrySnapshot> projected_snap_;
  mutable bool projected_dirty_ = true;
  std::string installation_directory_;
  std::string installation_directory_error_;  // 非空表示配置非法：依赖守卫的新增本地目录操作一律拒绝
  // 会话 header 索引：open 时载入既有会话，attach 时登记新会话；快照按此过滤已删除 sessionId。
  std::unordered_set<std::string> known_session_ids_;
  uint64_t next_subscription_id_ = 1;
  std::unordered_map<uint64_t, Handler> handlers_;
  std::mutex delete_mu_;
  std::shared_ptr<compat::SessionStore> session_store_;
  std::shared_ptr<SessionManager> session_manager_;
  std::shared_ptr<EventBus> runtime_bus_;
};

std::string mainDirectoryOf(const Environment& env);

}  // namespace dsh::agent
