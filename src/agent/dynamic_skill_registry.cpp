#include "agent/dynamic_skill_registry.h"

#include "agent/preset_registry.h"
#include "base/utf.h"
#include "compat/attachments.h"
#include "compat/paths.h"

#include <algorithm>
#include <fstream>
#include <mutex>
#include <sstream>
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

std::string escapeSkillXmlAttr(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (char c : value) {
    if (c == '&') out.append("&amp;");
    else if (c == '"') out.append("&quot;");
    else if (c == '<') out.append("&lt;");
    else out.push_back(c);
  }
  return out;
}

std::string escapeSkillXmlText(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (char c : value) {
    if (c == '&') out.append("&amp;");
    else if (c == '<') out.append("&lt;");
    else if (c == '>') out.append("&gt;");
    else out.push_back(c);
  }
  return out;
}

std::string formatSkillContentBlock(std::string_view name,
                                    std::string_view resources_body,
                                    std::string_view raw_content) {
  std::string out;
  out.reserve(name.size() + resources_body.size() + raw_content.size() + 128);
  out.append("<skill_content name=\"");
  out.append(escapeSkillXmlAttr(name));
  out.append("\">\n<skill_resources>\n");
  out.append(resources_body);
  out.append("\n</skill_resources>\n\n<skill_instructions>\n");
  out.append(raw_content);
  out.append("\n</skill_instructions>\n</skill_content>");
  return out;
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

std::string renderSkillContent(std::string_view name,
                               std::string_view base_dir,
                               std::string_view raw_content) {
  std::string resources;
  if (!base_dir.empty()) {
    resources = "Base directory for this skill: " + escapeSkillXmlText(base_dir) +
                "\nResolve relative paths mentioned by this skill against the base directory before using them. "
                "Load referenced resources only as needed.";
  } else {
    resources = "Load referenced resources only as needed.";
  }
  return formatSkillContentBlock(name, resources, raw_content);
}

std::string renderOpaqueSkillContent(std::string_view name,
                                     std::string_view opaque_desc,
                                     std::string_view raw_content) {
  const std::string resources =
      "Resources for this skill: " + escapeSkillXmlText(opaque_desc) +
      "\nLoad referenced resources only as needed.";
  return formatSkillContentBlock(name, resources, raw_content);
}

std::string renderProviderSkillContent(std::string_view name,
                                       std::string_view provider,
                                       std::string_view raw_content) {
  const std::string resources =
      "Resources for this skill are managed by provider \"" + escapeSkillXmlText(provider) +
      "\".\nLoad referenced resources only as needed.";
  return formatSkillContentBlock(name, resources, raw_content);
}

std::vector<compat::SkillDescriptor> collectOrderedSessionSkills(const SkillCatalogOptions& opts) {
  std::vector<compat::SkillDescriptor> all_skills;
  std::unordered_set<std::string> seen_names;
  std::vector<compat::SkillDescriptor> user_disk_skills;

  // 1) 项目工作区技能（最高优先级：先占名再判断调用权限，确保受限工作区技能正确屏蔽低优先级同名技能）
  if (!opts.query_ctx.is_remote_host) {
    for (auto& d : compat::discoverSkills(opts.dsh_home, opts.workspace_root)) {
      if (d.name.empty()) continue;
      if (d.from_workspace) {
        if (!seen_names.insert(d.name).second) continue;
        const bool allowed = opts.require_user_invocable ? d.user_invocable : !d.disable_model_invocation;
        if (!allowed) continue;
        all_skills.push_back(std::move(d));
      } else {
        user_disk_skills.push_back(std::move(d));
      }
    }
  }

  // 2) 上下文感知动态技能注册表（含所有已启用插件技能、连接器技能、上游技能与随包技能）
  if (opts.dynamic_skills != nullptr) {
    for (auto& entry : opts.dynamic_skills->collectAll(opts.query_ctx)) {
      if (entry.name.empty()) continue;
      if (!seen_names.insert(entry.name).second) continue;
      const bool allowed = opts.require_user_invocable ? entry.user_invocable : entry.model_invocable;
      if (!allowed) continue;
      all_skills.push_back({std::move(entry.name), std::move(entry.description), std::move(entry.resource_dir),
                            !entry.model_invocable, entry.user_invocable, false});
    }
  }

  // 3) 引导扩展与内置默认技能（优先于用户全局同名技能，不覆盖项目或动态技能；远端会话跳过本地磁盘技能）
  if (opts.extra_skills != nullptr) {
    for (const auto& sk : *opts.extra_skills) {
      if (sk.name.empty()) continue;
      if (opts.query_ctx.is_remote_host && !sk.skill_md_path.empty()) continue;
      if (opts.query_ctx.delegation_depth > 0 &&
          (sk.name == "official-plugins" || sk.name == "personalized-pages")) {
        continue;
      }
      if (!seen_names.insert(sk.name).second) continue;
      const bool allowed = opts.require_user_invocable ? sk.user_invocable : !sk.disable_model_invocation;
      if (!allowed) continue;
      all_skills.push_back(sk);
    }
  }

  auto ensureBuiltinSkill = [&](std::string name, std::string desc) {
    if (seen_names.insert(name).second) {
      all_skills.push_back({std::move(name), std::move(desc), {}, false});
    }
  };
  ensureBuiltinSkill(
      "dsh-doc",
      "Official guide for authoring custom Agent Presets, Plugin Bundles, and Skills in DSH-N.");
  ensureBuiltinSkill(
      "office",
      "Inspect, render, convert, and recalculate Word (.docx/.doc/.odt), Excel (.xlsx/.xls/.ods), PowerPoint (.pptx/.ppt/.odp), and PDF documents.");

  // 4) 用户全局磁盘技能（~/.dsh/skills、~/.agents/skills 等最低优先级回退）
  for (auto& d : user_disk_skills) {
    if (!seen_names.insert(d.name).second) continue;
    const bool allowed = opts.require_user_invocable ? d.user_invocable : !d.disable_model_invocation;
    if (!allowed) continue;
    all_skills.push_back(std::move(d));
  }

  if (opts.excluded_skills != nullptr && !opts.excluded_skills->empty()) {
    std::erase_if(all_skills, [&](const compat::SkillDescriptor& d) {
      return opts.excluded_skills->contains(d.name);
    });
  }
  std::sort(all_skills.begin(), all_skills.end(),
            [](const compat::SkillDescriptor& a, const compat::SkillDescriptor& b) { return a.name < b.name; });
  return all_skills;
}

std::optional<ResolvedSkillBody> resolveSkillContentForSession(
    std::string_view skill_name,
    const std::filesystem::path& dsh_home,
    const std::optional<std::filesystem::path>& workspace_root,
    const std::shared_ptr<DynamicSkillRegistry>& dyn_skills,
    bool allow_local_disk_skills,
    bool require_user_invocable,
    const SkillQueryContext& query_ctx,
    std::string* out_error,
    const std::vector<compat::SkillDescriptor>* extra_skills) {
  if (skill_name.empty()) return std::nullopt;
  const std::string name(skill_name);

  // 双向对齐远端隔离语义：任一侧声明远端宿主时均禁止扫描本地磁盘技能与暴露宿主机路径
  const bool allow_disk = allow_local_disk_skills && !query_ctx.is_remote_host;
  SkillQueryContext eff_qctx = query_ctx;
  eff_qctx.is_remote_host = !allow_disk;

  // 统一优先级：项目工作区技能 > 动态注册技能 > 扩展/内置虚拟技能 > 用户全局磁盘技能
  std::vector<compat::SkillDescriptor> disk_skills;
  if (allow_disk) {
    disk_skills = compat::discoverSkills(dsh_home, workspace_root);
  }
  struct DiskLookupResult {
    bool matched = false;
    std::optional<ResolvedSkillBody> body;
  };
  auto resolveDescriptorFromDisk = [&](const compat::SkillDescriptor& desc) -> DiskLookupResult {
    if (require_user_invocable && !desc.user_invocable) {
      if (out_error) *out_error = "Skill '" + name + "' is not available for user invocation.";
      return {true, std::nullopt};
    }
    if (!require_user_invocable && desc.disable_model_invocation) {
      if (out_error) *out_error = "Skill '" + name + "' is not available for model invocation.";
      return {true, std::nullopt};
    }
    std::ifstream in(compat::toNativeLongPath(desc.skill_md_path), std::ios::binary);
    if (!in.is_open()) {
      if (out_error) {
        *out_error = "Failed to read skill file: " + utf::wideToUtf8(desc.skill_md_path.wstring());
      }
      return {true, std::nullopt};
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string body = utf::normalizePipeBytesToUtf8(ss.str());
    std::string skill_dir = utf::wideToUtf8(desc.skill_md_path.parent_path().wstring());
    ResolvedSkillBody out;
    out.name = name;
    out.rendered_xml = renderSkillContent(name, skill_dir, body);
    out.provider = "filesystem";
    out.raw_content = std::move(body);
    out.resource_base_kind = SkillResourceBaseKind::Directory;
    out.resource_path = std::move(skill_dir);
    return {true, std::move(out)};
  };
  auto resolveFromDisk = [&](bool from_workspace) -> DiskLookupResult {
    if (!allow_disk) return {};
    auto it = std::find_if(disk_skills.begin(), disk_skills.end(), [&](const compat::SkillDescriptor& s) {
      return s.from_workspace == from_workspace && s.name == name;
    });
    if (it == disk_skills.end()) return {};
    return resolveDescriptorFromDisk(*it);
  };

  // 1) 项目工作区技能（最高优先级；命中同名即终结解析，即使调用方未传 out_error 亦不回退低优先级同名技能）
  if (auto ws = resolveFromDisk(true); ws.matched) {
    return std::move(ws.body);
  }

  // 2) 上下文感知动态技能注册表（含已启用插件注册的技能与虚拟/不透明技能）
  if (dyn_skills) {
    if (auto entry = dyn_skills->findByName(name, eff_qctx); entry.has_value()) {
      if (require_user_invocable && !entry->user_invocable) {
        if (out_error) *out_error = "Skill '" + name + "' is not available for user invocation.";
        return std::nullopt;
      }
      if (!require_user_invocable && !entry->model_invocable) {
        if (out_error) *out_error = "Skill '" + name + "' is not available for model invocation.";
        return std::nullopt;
      }
      auto body = entry->load_markdown ? entry->load_markdown() : std::nullopt;
      if (!body.has_value()) {
        if (out_error) *out_error = "Failed to load dynamic skill '" + name + "'.";
        return std::nullopt;
      }
      const std::string provider = entry->provider_id.empty() ? std::string("dynamic") : entry->provider_id;
      ResolvedSkillBody out;
      out.name = name;
      out.provider = provider;
      out.raw_content = *body;
      out.resource_base_kind = entry->resource_base_kind;
      if (entry->resource_base_kind == SkillResourceBaseKind::Opaque) {
        out.opaque_resource_desc = entry->opaque_resource_desc;
        out.rendered_xml = renderOpaqueSkillContent(name, entry->opaque_resource_desc, *body);
      } else if (allow_disk && !entry->resource_dir.empty()) {
        out.resource_path = utf::wideToUtf8(entry->resource_dir.wstring());
        out.rendered_xml = renderSkillContent(name, out.resource_path, *body);
      } else {
        out.rendered_xml = renderProviderSkillContent(name, provider, *body);
      }
      return out;
    }
  }

  // 3) 引导扩展与内置虚拟技能（子智能体过滤主会话独占推荐技能；远端会话跳过本地磁盘扩展技能）
  const bool blocked_subagent_virtual =
      (eff_qctx.delegation_depth > 0 && (name == "official-plugins" || name == "personalized-pages"));
  if (!blocked_subagent_virtual && extra_skills != nullptr) {
    auto eit = std::find_if(extra_skills->begin(), extra_skills->end(), [&](const compat::SkillDescriptor& s) {
      return s.name == name && (allow_disk || s.skill_md_path.empty());
    });
    if (eit != extra_skills->end()) {
      if (!eit->skill_md_path.empty()) {
        return std::move(resolveDescriptorFromDisk(*eit).body);
      }
      // 无磁盘路径的虚拟扩展描述符：先校验调用权限，再由下方内置虚拟技能解析正文
      if (require_user_invocable && !eit->user_invocable) {
        if (out_error) *out_error = "Skill '" + name + "' is not available for user invocation.";
        return std::nullopt;
      }
      if (!require_user_invocable && eit->disable_model_invocation) {
        if (out_error) *out_error = "Skill '" + name + "' is not available for model invocation.";
        return std::nullopt;
      }
    }
  }
  if (!blocked_subagent_virtual) {
    if (auto vbody = AgentPresetRegistry::findBuiltinVirtualSkillMarkdown(name, dsh_home)) {
      ResolvedSkillBody out;
      out.name = name;
      out.provider = "builtin";
      out.raw_content = *vbody;
      out.is_builtin = true;
      if (allow_disk) {
        out.resource_path = utf::wideToUtf8(dsh_home.wstring());
        out.rendered_xml = renderSkillContent(name, out.resource_path, *vbody);
      } else {
        out.rendered_xml = renderProviderSkillContent(name, "builtin", *vbody);
      }
      return out;
    }
  }

  // 4) 用户全局磁盘技能（~/.dsh/skills、~/.agents/skills 等最低优先级回退）
  return std::move(resolveFromDisk(false).body);
}

}  // namespace dsh::agent
