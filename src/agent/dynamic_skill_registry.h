#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::agent {

// 技能查询上下文：用于按委派深度与执行宿主门控动态技能可见性
struct SkillQueryContext {
  int delegation_depth = 0;
  bool is_remote_host = false;
  std::string session_id;
};

// 技能资源基址类型（Directory 对应本地/宿主目录，Opaque 对应由专用 CLI/提供方管理的非文件资源）
enum class SkillResourceBaseKind : uint8_t {
  Directory = 0,
  Opaque = 1,
};

// 动态技能条目描述与按需正文加载回调
struct DynamicSkillEntry {
  std::string name;
  std::string description;
  bool model_invocable = true;
  bool user_invocable = true;
  SkillResourceBaseKind resource_base_kind = SkillResourceBaseKind::Directory;
  std::filesystem::path resource_dir;
  std::string opaque_resource_desc;
  std::string provider_id;
  std::function<std::optional<std::string>()> load_markdown;
};

// 动态技能提供方接口（由插件或运行时底座实现，支持根据上下文动态裁剪）
class ISkillProvider {
public:
  virtual ~ISkillProvider() = default;
  virtual std::string providerId() const = 0;
  virtual std::vector<DynamicSkillEntry> listSkills(const SkillQueryContext& ctx) const = 0;
};

// 线程安全的上下文感知动态技能注册表（挂于 ToolRegistry，零外部依赖）
class DynamicSkillRegistry : public std::enable_shared_from_this<DynamicSkillRegistry> {
public:
  // RAII 注册句柄：析构时自动注销对应提供方并推进版本号
  class Registration {
  public:
    Registration() = default;
    Registration(std::weak_ptr<DynamicSkillRegistry> registry, uint64_t id) noexcept;
    Registration(const Registration&) = delete;
    Registration& operator=(const Registration&) = delete;
    Registration(Registration&& other) noexcept;
    Registration& operator=(Registration&& other) noexcept;
    ~Registration();

    void reset() noexcept;
    uint64_t id() const noexcept { return id_; }
    explicit operator bool() const noexcept { return id_ != 0; }

  private:
    std::weak_ptr<DynamicSkillRegistry> registry_;
    uint64_t id_ = 0;
  };

  uint64_t registerProvider(std::shared_ptr<ISkillProvider> provider);
  Registration registerProviderScoped(std::shared_ptr<ISkillProvider> provider);
  void unregisterProvider(uint64_t id);

  // 提供方内部技能集就绪或变化时递增版本号，通知上层刷新目录缓存
  void invalidate() noexcept;
  uint64_t revision() const noexcept;

  // 收集当前上下文可见的全部动态技能（先注册者优先去重，按名称字典序稳定输出）
  std::vector<DynamicSkillEntry> collectAll(const SkillQueryContext& ctx) const;

  // 按精确名称查找当前上下文可见的动态技能
  std::optional<DynamicSkillEntry> findByName(std::string_view name,
                                              const SkillQueryContext& ctx) const;

private:
  struct ProviderSlot {
    uint64_t id = 0;
    std::shared_ptr<ISkillProvider> provider;
  };

  mutable std::shared_mutex mu_;
  uint64_t next_id_ = 1;
  std::vector<ProviderSlot> providers_;
  std::atomic<uint64_t> revision_{1};
};

}  // namespace dsh::agent
