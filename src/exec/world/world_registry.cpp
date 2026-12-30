#include "exec/world/world_registry.h"

#include "base/utf.h"
#include "exec/world/local_world.h"
#include "exec/ssh/ssh_config.h"
#include "base/utf.h"

#include <filesystem>
#include <mutex>
#include <string>

namespace dsh::exec {

namespace {

using SessionLocalWorldMap = std::unordered_map<std::string, std::shared_ptr<agent::IExecutionWorld>>;

// session_local_worlds_ 的 key 为 session_id + "|" + workspace_key（含 root 与 mode）。
void eraseSessionLocalWorlds(SessionLocalWorldMap& map, std::string_view session_id) {
  const std::string prefix = std::string(session_id) + "|";
  for (auto it = map.begin(); it != map.end();) {
    if (it->first.starts_with(prefix)) it = map.erase(it);
    else ++it;
  }
}

}  // namespace

WorldRegistry::WorldRegistry(agent::SandboxMode default_mode) : default_mode_(default_mode) {}

agent::SandboxMode WorldRegistry::defaultSandboxMode() const noexcept {
  std::shared_lock lk(mu_);
  return default_mode_;
}

void WorldRegistry::setDefaultSandboxMode(agent::SandboxMode mode) {
  std::unique_lock lk(mu_);
  default_mode_ = mode;
}

void WorldRegistry::addAdditionalWritableRoot(std::filesystem::path dir) {
  std::unique_lock lk(mu_);
  additional_writable_roots_.push_back(dir);
  for (auto& [_, w] : local_cache_) {
    if (auto lw = std::dynamic_pointer_cast<LocalWorld>(w)) {
      lw->addWritableRoot(dir);
    }
  }
  for (auto& [_, w] : session_worlds_) {
    if (auto lw = std::dynamic_pointer_cast<LocalWorld>(w)) {
      lw->addWritableRoot(dir);
    }
  }
  for (auto& [_, w] : session_local_worlds_) {
    if (auto lw = std::dynamic_pointer_cast<LocalWorld>(w)) {
      lw->addWritableRoot(dir);
    }
  }
}

void WorldRegistry::registerProvider(std::string scheme, WorldProvider provider) {
  if (scheme.empty() || !provider) return;
  std::unique_lock lk(mu_);
  providers_[std::move(scheme)] = std::move(provider);
}

void WorldRegistry::unregisterProvider(std::string_view scheme) {
  std::unique_lock lk(mu_);
  providers_.erase(std::string(scheme));
}

void WorldRegistry::bindSessionWorld(std::string session_id, std::shared_ptr<agent::IExecutionWorld> world) {
  if (session_id.empty() || !world) return;
  std::unique_lock lk(mu_);
  eraseSessionLocalWorlds(session_local_worlds_, session_id);
  session_worlds_[std::move(session_id)] = std::move(world);
}

std::shared_ptr<agent::IExecutionWorld> WorldRegistry::createHostWorld(
    std::optional<std::string_view> host_id, std::string_view cwd, std::string_view local_root,
    agent::SandboxMode mode) const {
  if (!host_id.has_value() || host_id->empty()) {
    if (cwd.empty() && (local_root.empty() || local_root.starts_with("ssh://"))) {
      auto local = std::make_shared<LocalWorld>(std::filesystem::current_path(), mode);
      std::shared_lock lk(mu_);
      for (const auto& extra : additional_writable_roots_) local->addWritableRoot(extra);
      return local;
    }
    const std::filesystem::path root = cwd.empty()
        ? std::filesystem::path(utf::utf8ToWide(std::string(local_root)))
        : std::filesystem::path(utf::utf8ToWide(std::string(cwd)));
    auto local = std::make_shared<LocalWorld>(root, mode);
    std::shared_lock lk(mu_);
    for (const auto& extra : additional_writable_roots_) local->addWritableRoot(extra);
    return local;
  }
  const std::string norm = ssh::normalizeRemotePosixPath(cwd.empty() ? "/" : cwd, "/");
  const std::string uri = ssh::formatSshWorkspaceUri(*host_id, norm);
  WorldProvider provider;
  {
    std::shared_lock lk(mu_);
    if (auto it = providers_.find("ssh"); it != providers_.end()) provider = it->second;
  }
  if (!provider) return nullptr;
  auto res = provider(uri, mode);
  return res && res.value() ? res.value() : nullptr;
}

std::shared_ptr<agent::IExecutionWorld> WorldRegistry::bindHostWorld(
    std::string_view session_id, std::optional<std::string_view> host_id, std::string_view cwd,
    std::string_view local_root, agent::SandboxMode mode) {
  auto world = createHostWorld(host_id, cwd, local_root, mode);
  if (world) bindSessionWorld(std::string(session_id), world);
  return world;
}

void WorldRegistry::unbindSessionWorld(std::string_view session_id) {
  std::unique_lock lk(mu_);
  session_worlds_.erase(std::string(session_id));
}

std::shared_ptr<agent::IExecutionWorld> WorldRegistry::findSessionWorld(std::string_view session_id) const {
  std::shared_lock lk(mu_);
  auto it = session_worlds_.find(std::string(session_id));
  return it != session_worlds_.end() ? it->second : nullptr;
}

std::shared_ptr<agent::IExecutionWorld> WorldRegistry::resolve(std::string_view session_id,
                                                        std::string_view workspace_uri) const {
  return resolveForMode(session_id, workspace_uri, defaultSandboxMode());
}

std::shared_ptr<agent::IExecutionWorld> WorldRegistry::resolveForMode(std::string_view session_id,
                                                               std::string_view workspace_uri,
                                                               agent::SandboxMode mode) const {
  WorldProvider scheme_provider;
  {
    std::shared_lock lk(mu_);
    if (!session_id.empty()) {
      if (auto it = session_worlds_.find(std::string(session_id)); it != session_worlds_.end() && it->second) {
        if (it->second->sandboxMode() != mode) it->second->setSandboxMode(mode);
        return it->second;
      }
    }
    const size_t sep = workspace_uri.find("://");
    if (sep != std::string_view::npos && sep > 1) {
      const std::string scheme(workspace_uri.substr(0, sep));
      if (auto pit = providers_.find(scheme); pit != providers_.end()) {
        scheme_provider = pit->second;
      }
    }
  }

  if (scheme_provider) {
    if (auto res = scheme_provider(workspace_uri, mode); res && res.value()) {
      return res.value();
    }
  }

  std::filesystem::path ws_path = workspace_uri.empty()
                                      ? std::filesystem::current_path()
                                      : std::filesystem::path(utf::utf8ToWide(workspace_uri));
  // 按 (规范工作区路径, SandboxMode) 联合缓存，确保同工作区不同权限会话完全隔离互不串台
  const std::string key =
      utf::wideToUtf8(ws_path.lexically_normal().wstring()) + "|" + std::string(agent::sandboxModeName(mode));
  const std::string local_session_key = std::string(session_id) + "|" + key;

  std::unique_lock lk(mu_);
  // 等待锁期间可能已有其他线程为同一会话绑定世界，必须重新检查。
  if (!session_id.empty()) {
    if (auto it = session_worlds_.find(std::string(session_id)); it != session_worlds_.end() && it->second) {
      if (it->second->sandboxMode() != mode) it->second->setSandboxMode(mode);
      return it->second;
    }
  }
  auto it = local_cache_.find(key);
  if (it == local_cache_.end() || !it->second) {
    auto created = std::make_shared<LocalWorld>(std::move(ws_path), mode);
    for (const auto& extra : additional_writable_roots_) {
      created->addWritableRoot(extra);
    }
    it = local_cache_.emplace(key, std::move(created)).first;
  }
  // 本地缓存只作为模板；每个会话缓存自己的 LocalWorld 克隆，环境附加可写根绝不能污染同目录其他会话。
  if (!session_id.empty()) {
    if (auto it2 = session_local_worlds_.find(local_session_key); it2 != session_local_worlds_.end() && it2->second) {
      // 同 key 命中即同一 root+mode；若外部改过该会话世界模式，只校正本会话克隆，绝不动模板/其他会话。
      if (it2->second->sandboxMode() != mode) it2->second->setSandboxMode(mode);
      return it2->second;
    }
    if (auto local = std::dynamic_pointer_cast<LocalWorld>(it->second)) {
      auto isolated = local->cloneWithSandboxMode(mode);
      // 同会话换 root/mode 时旧 key 不再命中；清掉旧克隆，后续按新 key 重建正确 root。
      eraseSessionLocalWorlds(session_local_worlds_, session_id);
      session_local_worlds_.emplace(local_session_key, isolated);
      return isolated;
    }
  }
  return it->second;
}

}  // namespace dsh::exec
