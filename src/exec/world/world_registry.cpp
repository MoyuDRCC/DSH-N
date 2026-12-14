#include "exec/world/world_registry.h"

#include "base/utf.h"
#include "exec/world/local_world.h"

#include <filesystem>
#include <mutex>

namespace dsh::exec {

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
  session_worlds_[std::move(session_id)] = std::move(world);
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

  std::unique_lock lk(mu_);
  if (auto it = local_cache_.find(key); it != local_cache_.end() && it->second) {
    return it->second;
  }
  auto created = std::make_shared<LocalWorld>(std::move(ws_path), mode);
  for (const auto& extra : additional_writable_roots_) {
    created->addWritableRoot(extra);
  }
  local_cache_[key] = created;
  return created;
}

}  // namespace dsh::exec
