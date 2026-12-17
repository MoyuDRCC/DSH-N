#pragma once

#include "compat/attachments.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_set>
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

// 统一渲染技能正文为规范 <skill_content> 块（供 skill 工具与 AgentLoop /skill 显式注入共享）
std::string renderSkillContent(std::string_view name,
                               std::string_view base_dir,
                               std::string_view raw_content);

// 渲染不透明资源描述类型的技能正文（Opaque resourceBase）
std::string renderOpaqueSkillContent(std::string_view name,
                                     std::string_view opaque_desc,
                                     std::string_view raw_content);

// 渲染无显式目录的 Provider 托管虚拟技能正文
std::string renderProviderSkillContent(std::string_view name,
                                       std::string_view provider,
                                       std::string_view raw_content);

// 会话级技能 4 级解析结果（同时承载渲染后的 <skill_content> 块与工具元数据）
struct ResolvedSkillBody {
  std::string name;
  std::string rendered_xml;
  std::string provider;
  std::string raw_content;
  SkillResourceBaseKind resource_base_kind = SkillResourceBaseKind::Directory;
  std::string resource_path;
  std::string opaque_resource_desc;
  bool is_builtin = false;
};

// 会话级技能目录聚合选项（供模型 <available_skills> 与输入栏 /skill 补全共用单一 4 级顺序）
struct SkillCatalogOptions {
  std::filesystem::path dsh_home;
  std::optional<std::filesystem::path> workspace_root;
  const DynamicSkillRegistry* dynamic_skills = nullptr;
  SkillQueryContext query_ctx;
  const std::vector<compat::SkillDescriptor>* extra_skills = nullptr;
  const std::unordered_set<std::string>* excluded_skills = nullptr;
  bool require_user_invocable = false;  // true=用户输入栏 / 菜单；false=模型 <available_skills>
};

// 统一按「项目工作区 > 动态技能注册表 > 内置/随附技能 > 用户全局磁盘技能」4 级顺序收集并去重会话技能目录；
// 高优先级同名技能即使调用权限受限亦屏蔽低优先级同名项，确保目录展示与正文解析严格一致
std::vector<compat::SkillDescriptor> collectOrderedSessionSkills(const SkillCatalogOptions& opts);

// 统一按「项目工作区 > 动态技能注册表 > 扩展/内置虚拟技能 > 用户全局磁盘技能」4 级顺序解析并渲染技能正文，
// 不盲扫未启用插件包目录，消除 N+1 遍扫描与已禁用插件技能泄露
std::optional<ResolvedSkillBody> resolveSkillContentForSession(
    std::string_view skill_name,
    const std::filesystem::path& dsh_home,
    const std::optional<std::filesystem::path>& workspace_root,
    const std::shared_ptr<DynamicSkillRegistry>& dyn_skills,
    bool allow_local_disk_skills,
    bool require_user_invocable = false,
    const SkillQueryContext& query_ctx = {},
    std::string* out_error = nullptr,
    const std::vector<compat::SkillDescriptor>* extra_skills = nullptr);

}  // namespace dsh::agent
