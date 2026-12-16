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

std::optional<ResolvedSkillBody> resolveSkillContentForSession(
    std::string_view skill_name,
    const std::filesystem::path& dsh_home,
    const std::optional<std::filesystem::path>& workspace_root,
    const std::shared_ptr<DynamicSkillRegistry>& dyn_skills,
    bool allow_local_disk_skills,
    bool require_user_invocable,
    const SkillQueryContext& query_ctx,
    std::string* out_error) {
  if (skill_name.empty()) return std::nullopt;
  const std::string name(skill_name);

  SkillQueryContext eff_qctx = query_ctx;
  if (!allow_local_disk_skills) {
    eff_qctx.is_remote_host = true;
  }

  // 1) 本机磁盘技能（仅扫描用户与工作区标准技能目录，不盲扫未启用插件包目录）
  if (allow_local_disk_skills) {
    const auto disk_skills = compat::discoverSkills(dsh_home, workspace_root);
    if (auto it = std::find_if(disk_skills.begin(), disk_skills.end(),
                               [&](const compat::SkillDescriptor& s) { return s.name == name; });
        it != disk_skills.end()) {
      if (require_user_invocable && !it->user_invocable) {
        if (out_error) *out_error = "Skill '" + name + "' is not available for user invocation.";
        return std::nullopt;
      }
      if (!require_user_invocable && it->disable_model_invocation) {
        if (out_error) *out_error = "Skill '" + name + "' is not available for model invocation.";
        return std::nullopt;
      }
      std::ifstream in(compat::toNativeLongPath(it->skill_md_path), std::ios::binary);
      if (!in.is_open()) {
        if (out_error) {
          *out_error = "Failed to read skill file: " + utf::wideToUtf8(it->skill_md_path.wstring());
        }
        return std::nullopt;
      }
      std::ostringstream ss;
      ss << in.rdbuf();
      std::string body = utf::normalizePipeBytesToUtf8(ss.str());
      std::string skill_dir = utf::wideToUtf8(it->skill_md_path.parent_path().wstring());
      ResolvedSkillBody out;
      out.name = name;
      out.rendered_xml = renderSkillContent(name, skill_dir, body);
      out.provider = "filesystem";
      out.raw_content = std::move(body);
      out.resource_base_kind = SkillResourceBaseKind::Directory;
      out.resource_path = std::move(skill_dir);
      return out;
    }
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
      } else if (!entry->resource_dir.empty()) {
        out.resource_path = utf::wideToUtf8(entry->resource_dir.wstring());
        out.rendered_xml = renderSkillContent(name, out.resource_path, *body);
      } else {
        out.rendered_xml = renderProviderSkillContent(name, provider, *body);
      }
      return out;
    }
  }

  // 3) 内置虚拟技能回退（子智能体过滤主会话独占推荐技能）
  const bool blocked_subagent_virtual =
      (eff_qctx.delegation_depth > 0 && (name == "official-plugins" || name == "personalized-pages"));
  if (!blocked_subagent_virtual) {
    if (auto vbody = AgentPresetRegistry::findBuiltinVirtualSkillMarkdown(name, dsh_home)) {
      ResolvedSkillBody out;
      out.name = name;
      out.provider = "builtin";
      out.raw_content = *vbody;
      out.is_builtin = true;
      if (allow_local_disk_skills) {
        out.resource_path = utf::wideToUtf8(dsh_home.wstring());
        out.rendered_xml = renderSkillContent(name, out.resource_path, *vbody);
      } else {
        out.rendered_xml = renderProviderSkillContent(name, "builtin", *vbody);
      }
      return out;
    }
  }

  return std::nullopt;
}

}  // namespace dsh::agent
