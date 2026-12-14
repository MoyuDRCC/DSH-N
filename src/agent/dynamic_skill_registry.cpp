#include "agent/dynamic_skill_registry.h"

#include <algorithm>
#include <mutex>
#include <unordered_set>
#include <utility>

namespace dsh::agent {

namespace {

// 远端执行宿主自动过滤依赖本机目录或本机不透明 CLI 资源的动态技能
bool isUsableOnHost(const DynamicSkillEntry& entry, const SkillQueryContext& ctx) noexcept {
  if (!ctx.is_remote_host) return true;
  if (entry.resource_base_kind == SkillResourceBaseKind::Opaque) return false;
  return entry.resource_dir.empty();
}

}  // namespace

DynamicSkillRegistry::Registration::Registration(std::weak_ptr<DynamicSkillRegistry> registry,
                                                 uint64_t id) noexcept
    : registry_(std::move(registry)), id_(id) {}

DynamicSkillRegistry::Registration::Registration(Registration&& other) noexcept
    : registry_(std::move(other.registry_)), id_(std::exchange(other.id_, 0)) {}

DynamicSkillRegistry::Registration& DynamicSkillRegistry::Registration::operator=(
    Registration&& other) noexcept {
  if (this != &other) {
    reset();
    registry_ = std::move(other.registry_);
    id_ = std::exchange(other.id_, 0);
  }
  return *this;
}

DynamicSkillRegistry::Registration::~Registration() {
  reset();
}

void DynamicSkillRegistry::Registration::reset() noexcept {
  const uint64_t id = std::exchange(id_, 0);
  if (id == 0) return;
  if (auto reg = registry_.lock()) {
    reg->unregisterProvider(id);
  }
  registry_.reset();
}

uint64_t DynamicSkillRegistry::registerProvider(std::shared_ptr<ISkillProvider> provider) {
  if (!provider) return 0;
  uint64_t id = 0;
  {
    std::unique_lock lk(mu_);
    id = next_id_++;
    providers_.push_back(ProviderSlot{id, std::move(provider)});
  }
  invalidate();
  return id;
}

DynamicSkillRegistry::Registration DynamicSkillRegistry::registerProviderScoped(
    std::shared_ptr<ISkillProvider> provider) {
  const uint64_t id = registerProvider(std::move(provider));
  if (id == 0) return {};
  return Registration{weak_from_this(), id};
}

void DynamicSkillRegistry::unregisterProvider(uint64_t id) {
  if (id == 0) return;
  bool removed = false;
  {
    std::unique_lock lk(mu_);
    const size_t before = providers_.size();
    std::erase_if(providers_, [id](const ProviderSlot& slot) { return slot.id == id; });
    removed = (providers_.size() != before);
  }
  if (removed) invalidate();
}

void DynamicSkillRegistry::invalidate() noexcept {
  revision_.fetch_add(1, std::memory_order_acq_rel);
}

uint64_t DynamicSkillRegistry::revision() const noexcept {
  return revision_.load(std::memory_order_acquire);
}

std::vector<DynamicSkillEntry> DynamicSkillRegistry::collectAll(const SkillQueryContext& ctx) const {
  // 锁内仅快照提供方列表，避免持锁回调外部提供方引发锁序反转
  std::vector<std::shared_ptr<ISkillProvider>> snapshot;
  {
    std::shared_lock lk(mu_);
    snapshot.reserve(providers_.size());
    for (const auto& slot : providers_) {
      if (slot.provider) snapshot.push_back(slot.provider);
    }
  }

  std::vector<DynamicSkillEntry> out;
  std::unordered_set<std::string> seen;
  for (const auto& provider : snapshot) {
    const std::string fallback_pid = provider->providerId();
    for (auto& entry : provider->listSkills(ctx)) {
      if (entry.name.empty()) continue;
      if (!isUsableOnHost(entry, ctx)) continue;
      if (!seen.insert(entry.name).second) continue;
      if (entry.provider_id.empty()) entry.provider_id = fallback_pid;
      out.push_back(std::move(entry));
    }
  }
  std::sort(out.begin(), out.end(),
            [](const DynamicSkillEntry& a, const DynamicSkillEntry& b) { return a.name < b.name; });
  return out;
}

std::optional<DynamicSkillEntry> DynamicSkillRegistry::findByName(std::string_view name,
                                                                  const SkillQueryContext& ctx) const {
  if (name.empty()) return std::nullopt;
  std::vector<std::shared_ptr<ISkillProvider>> snapshot;
  {
    std::shared_lock lk(mu_);
    snapshot.reserve(providers_.size());
    for (const auto& slot : providers_) {
      if (slot.provider) snapshot.push_back(slot.provider);
    }
  }

  for (const auto& provider : snapshot) {
    const std::string fallback_pid = provider->providerId();
    for (auto& entry : provider->listSkills(ctx)) {
      if (entry.name != name) continue;
      if (!isUsableOnHost(entry, ctx)) continue;
      if (entry.provider_id.empty()) entry.provider_id = fallback_pid;
      return std::move(entry);
    }
  }
  return std::nullopt;
}

}  // namespace dsh::agent
