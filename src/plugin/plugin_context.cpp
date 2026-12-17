#include "plugin/plugin_context.h"

#include "agent/dynamic_skill_registry.h"
#include "base/utf.h"
#include "compat/paths.h"

#include <fstream>
#include <sstream>

namespace dsh::plugin {

void PluginScope::defer(std::function<void()> cleanup) {
  if (cleanup) {
    cleanups_.push_back(std::move(cleanup));
  }
}

void PluginScope::bind(Subscription sub) {
  auto holder = std::make_shared<Subscription>(std::move(sub));
  cleanups_.push_back([holder]() mutable { holder->reset(); });
}

void PluginScope::recordComponent(PluginComponentInfo comp) {
  if (comp.id.empty()) return;
  std::scoped_lock lk(comp_mu_);
  for (auto& existing : components_) {
    if (existing.kind == comp.kind && existing.id == comp.id) {
      existing = std::move(comp);
      return;
    }
  }
  components_.push_back(std::move(comp));
}

std::vector<PluginComponentInfo> PluginScope::components() const {
  std::scoped_lock lk(comp_mu_);
  return components_;
}

void PluginScope::reset() noexcept {
  stop_src_.request_stop();
  for (auto it = cleanups_.rbegin(); it != cleanups_.rend(); ++it) {
    if (*it) {
      try {
        (*it)();
      } catch (...) {
      }
    }
  }
  cleanups_.clear();
  std::scoped_lock lk(comp_mu_);
  components_.clear();
}

PluginContext::PluginContext(std::string plugin_id,
                             nlohmann::json resolved_config,
                             PluginHostServices& host,
                             PluginScope& scope)
    : plugin_id_(std::move(plugin_id)),
      config_(std::move(resolved_config)),
      host_(host),
      scope_(scope) {}

std::filesystem::path PluginContext::dataDir() const {
  // 外部插件专属数据目录统一隔离至 $DSH_HOME/dsh-native/plugin-data/<id>，绝不触碰原版 DSH 同名数据
  std::filesystem::path dir = compat::nativeDataDir(host_.dsh_home) / "plugin-data" / plugin_id_;
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  return dir;
}

namespace {

bool isComponentDisabledInConfig(const nlohmann::json& cfg, std::string_view kind, std::string_view id) {
  if (!cfg.is_object() || !cfg.contains("__disabled_components") || !cfg["__disabled_components"].is_array()) {
    return false;
  }
  const std::string key = std::string(kind) + ":" + std::string(id);
  for (const auto& item : cfg["__disabled_components"]) {
    if (item.is_string() && item.get_ref<const std::string&>() == key) return true;
  }
  return false;
}

}  // namespace

bool PluginContext::isComponentDisabled(std::string_view kind, std::string_view id) const {
  return isComponentDisabledInConfig(config_, kind, id);
}

void PluginContext::registerTool(std::shared_ptr<agent::ITool> tool) {
  if (!host_.tools || !tool) return;
  const auto sc = tool->schema();
  const std::string tname = sc.name;
  const bool disabled = isComponentDisabledInConfig(config_, "tool", tname);
  scope_.recordComponent({"tool", tname, sc.description, !disabled, true});
  if (disabled) return;
  host_.tools->registerTool(std::move(tool));
  auto tools_ref = host_.tools;
  scope_.defer([tools_ref, tname]() { tools_ref->unregisterTool(tname); });
}

void PluginContext::registerSlashCommand(agent::SlashCommandSpec spec, agent::SlashCommandHandler handler) {
  if (!host_.slash_commands || spec.name.empty() || !handler) return;
  spec.plugin_id = plugin_id_;
  const std::string cname = spec.name;
  const std::string cdesc_en = spec.summary_en.empty() ? spec.summary_zh : spec.summary_en;
  const std::string cdesc_zh = spec.summary_zh.empty() ? spec.summary_en : spec.summary_zh;
  const std::string cid = "/" + cname;
  const bool disabled = isComponentDisabledInConfig(config_, "command", cid);
  scope_.recordComponent({"command", cid, cdesc_en, !disabled, true, cdesc_zh});
  if (disabled) return;
  host_.slash_commands->registerCommand(std::move(spec), std::move(handler));
  auto cmds_ref = host_.slash_commands;
  scope_.defer([cmds_ref, cname]() { cmds_ref->unregisterCommand(cname); });
}

void PluginContext::registerBundledSkill(compat::SkillDescriptor skill) {
  if (skill.name.empty()) return;
  const bool disabled = isComponentDisabledInConfig(config_, "skill", skill.name);
  scope_.recordComponent({"skill", skill.name, skill.description, !disabled, true});
  if (disabled) return;

  // 优先注入 DynamicSkillRegistry 作为统一单一事实来源，使 <available_skills>、skill 工具与输入栏 /skill 共用同一解析路径
  if (auto dyn = dynamicSkills()) {
    class BundledSkillProvider final : public agent::ISkillProvider {
    public:
      BundledSkillProvider(std::string pid, compat::SkillDescriptor sk)
          : pid_(std::move(pid)), sk_(std::move(sk)) {}
      std::string providerId() const override { return pid_; }
      std::vector<agent::DynamicSkillEntry> listSkills(const agent::SkillQueryContext& ctx) const override {
        if (ctx.delegation_depth > 0 &&
            (sk_.name == "official-plugins" || sk_.name == "personalized-pages")) {
          return {};
        }
        agent::DynamicSkillEntry entry;
        entry.name = sk_.name;
        entry.description = sk_.description;
        entry.model_invocable = !sk_.disable_model_invocation;
        entry.user_invocable = sk_.user_invocable;
        entry.resource_base_kind = agent::SkillResourceBaseKind::Directory;
        entry.resource_dir = sk_.skill_md_path.empty() ? std::filesystem::path{} : sk_.skill_md_path.parent_path();
        entry.provider_id = pid_;
        const auto md_path = sk_.skill_md_path;
        entry.load_markdown = [md_path]() -> std::optional<std::string> {
          if (md_path.empty()) return std::nullopt;
          std::ifstream in(compat::toNativeLongPath(md_path), std::ios::binary);
          if (!in.is_open()) return std::nullopt;
          std::ostringstream ss;
          ss << in.rdbuf();
          return utf::normalizePipeBytesToUtf8(ss.str());
        };
        return {std::move(entry)};
      }

    private:
      std::string pid_;
      compat::SkillDescriptor sk_;
    };
    auto reg = std::make_shared<agent::DynamicSkillRegistry::Registration>(
        dyn->registerProviderScoped(std::make_shared<BundledSkillProvider>(plugin_id_, std::move(skill))));
    scope_.defer([reg]() mutable { reg->reset(); });
    return;
  }

  if (!host_.bus) return;
  scope_.bind(host_.bus->intercept<agent::SessionBootstrapContext>(
      [sk = std::move(skill)](agent::SessionBootstrapContext& boot, const std::function<void()>& next) {
        boot.extra_skills.push_back(sk);
        next();
      }));
}

void PluginContext::registerBootstrapContributor(
    std::function<std::optional<agent::SessionBootstrapItem>(const agent::SessionRef&)> fn) {
  if (!host_.bus || !fn) return;
  scope_.bind(host_.bus->intercept<agent::SessionBootstrapContext>(
      [cb = std::move(fn)](agent::SessionBootstrapContext& boot, const std::function<void()>& next) {
        if (auto item = cb(boot.session); item.has_value()) {
          boot.extra_items.push_back(std::move(*item));
        }
        next();
      }));
}

void PluginContext::registerWorldProvider(std::string scheme, exec::WorldProvider provider) {
  if (!host_.worlds || scheme.empty() || !provider) return;
  host_.worlds->registerProvider(scheme, std::move(provider));
  scope_.recordComponent({"world", scheme + "://", "Execution world provider", true, false, "执行世界提供器"});
  auto worlds_ref = host_.worlds;
  scope_.defer([worlds_ref, scheme]() { worlds_ref->unregisterProvider(scheme); });
}

Result<void> PluginContext::emitSessionPluginEvent(std::string_view session_id,
                                                   std::string_view event_name,
                                                   nlohmann::json data) {
  if (!host_.session_mgr) {
    return Error::make(ErrorDomain::Internal, "NO_SESSION_MANAGER", "SessionManager is not initialized");
  }
  auto live = host_.session_mgr->findLiveSession(session_id);
  if (!live) {
    return Error::make(ErrorDomain::Internal, "SESSION_NOT_LIVE",
                       "Session is not live-attached: " + std::string(session_id));
  }
  return live->appendPluginEvent(plugin_id_, event_name, std::move(data));
}

std::shared_ptr<agent::DynamicSkillRegistry> PluginContext::dynamicSkills() const noexcept {
  return host_.tools ? host_.tools->dynamicSkills() : nullptr;
}

bool PluginContext::openExternalUrl(std::string_view url) const {
  if (!host_.open_external_url || url.empty()) return false;
  return host_.open_external_url(url);
}

void PluginContext::registerShutdownHook(std::function<void()> hook, std::string_view hook_key) const {
  if (host_.register_shutdown_hook && hook) {
    // 组合插件 ID 与钩子键实现按插件幂等覆盖，防止插件重启时钩子重复累积
    const std::string full_key =
        hook_key.empty() ? plugin_id_ : (plugin_id_ + ":" + std::string(hook_key));
    host_.register_shutdown_hook(full_key, std::move(hook));
  }
}

void PluginContext::reportRuntimeError(std::string err) const {
  if (host_.on_plugin_runtime_error) {
    host_.on_plugin_runtime_error(plugin_id_, std::move(err));
  }
}

std::function<void(std::string)> PluginContext::runtimeErrorReporter() const {
  auto cb = host_.on_plugin_runtime_error;
  std::string pid = plugin_id_;
  return [cb = std::move(cb), pid = std::move(pid)](std::string err) {
    if (cb) cb(pid, std::move(err));
  };
}

std::function<void(PluginComponentInfo)> PluginContext::dynamicComponentRecorder() const {
  auto cb = host_.on_plugin_component_recorded;
  std::string pid = plugin_id_;
  return [cb = std::move(cb), pid = std::move(pid)](PluginComponentInfo comp) {
    if (cb) cb(pid, std::move(comp));
  };
}

}  // namespace dsh::plugin
