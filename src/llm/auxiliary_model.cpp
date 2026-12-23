#include "llm/auxiliary_model.h"

#include "base/log.h"
#include "llm/provider.h"

#include <algorithm>
#include <utility>

namespace dsh::llm {

namespace {

const std::vector<compat::AuxiliaryModelRoute>& builtinCandidates() {
  static const std::vector<compat::AuxiliaryModelRoute> kCandidates = {
      {"deepseek-account", "deepseek-flash"},
      {"deepseek-official", "deepseek-flash"},
  };
  return kCandidates;
}

const std::vector<AuxiliaryTaskDescriptor>& builtinDescriptors() {
  static const std::vector<AuxiliaryTaskDescriptor> kDescriptors = {
      {"session-title", "auxiliary-model-session-title", "Session titles", "会话标题", true, true, "sessionLog", "session-titles"},
      {"timeline-report", "auxiliary-model-timeline-report", "Timeline reports", "时间线报告", true, false, "history", "timeline"},
      {"translation", "auxiliary-model-translation", "Translation", "翻译", true, true, "", "cot-translation"},
      {"auto-review", "auxiliary-model-auto-review", "Auto review", "自动审查", false, false, "fullAccess", "auto-review"},
  };
  return kDescriptors;
}

std::vector<compat::AuxiliaryModelRoute> effectiveCandidates(const compat::AuxiliaryModelSharedConfig& shared) {
  return shared.candidates_configured ? shared.candidates : builtinCandidates();
}

// 在已加载模型列表中查找自动候选；providers 为空（无目录能力）时退化为按配置顺序信任第一个候选。
std::optional<compat::AuxiliaryModelRoute> firstAvailableCandidate(
    const compat::AuxiliaryModelSharedConfig& shared, const ProviderRegistry* providers) {
  for (const auto& candidate : effectiveCandidates(shared)) {
    if (candidate.provider.empty() || candidate.model.empty()) continue;
    if (!providers) return candidate;
    if (!providers->providerHasCredentials(candidate.provider)) continue;
    if (providers->findModelDefinition(candidate.provider, candidate.model).has_value()) return candidate;
  }
  return std::nullopt;
}

bool supportsEffort(const compat::ModelDefinition* definition, std::string_view effort) {
  if (!definition || !definition->has_reasoning_efforts) return false;
  for (const auto& [level, _] : definition->reasoning_efforts) {
    if (level == effort) return true;
  }
  return false;
}

Error unavailableSelection() {
  return Error::make(ErrorDomain::Llm, "AUXILIARY_MODEL_UNAVAILABLE",
                     "Select a primary model or set an auxiliary model.");
}

}  // namespace

const std::vector<AuxiliaryTaskDescriptor>& auxiliaryTaskDescriptors() { return builtinDescriptors(); }

const AuxiliaryTaskDescriptor* findAuxiliaryTaskDescriptor(std::string_view id) {
  for (const auto& descriptor : builtinDescriptors()) {
    if (descriptor.id == id) return &descriptor;
  }
  return nullptr;
}

const std::vector<compat::AuxiliaryModelRoute>& defaultAuxiliaryCandidates() { return builtinCandidates(); }

AutomaticPreview previewAutomaticRoute(const compat::AuxiliaryModelSharedConfig& shared,
                                       const AuxiliaryCatalog& catalog) {
  for (const auto& candidate : effectiveCandidates(shared)) {
    if (candidate.provider.empty() || candidate.model.empty()) continue;
    const auto it = catalog.find(candidate.provider);
    if (it == catalog.end()) continue;  // 该提供方未查询：继续下一候选
    if (!it->second.has_value()) return AutomaticPreview{AutomaticPreview::Kind::Blocked, {}, {}};
    if (std::find(it->second->begin(), it->second->end(), candidate.model) != it->second->end()) {
      return AutomaticPreview{AutomaticPreview::Kind::Route, candidate.provider, candidate.model};
    }
  }
  return AutomaticPreview{AutomaticPreview::Kind::Primary, {}, {}};
}

Result<AuxiliarySelection> resolveAuxiliaryTask(
    const compat::AuxiliaryModelSharedConfig& shared,
    const compat::AuxiliaryModelTaskConfig* task_preference,
    const AuxiliaryTaskDescriptor& descriptor,
    const std::optional<compat::AuxiliaryModelRoute>& primary,
    const ProviderRegistry* providers,
    const std::function<void(const std::string&)>& warn) {
  // 1) 任务选择来源：未覆盖时按任务声明默认（auxiliary 或 primary），覆盖时取 primary/auxiliary/exact。
  compat::AuxiliaryModelChoiceKind source = descriptor.default_auxiliary ? compat::AuxiliaryModelChoiceKind::Auxiliary
                                                                          : compat::AuxiliaryModelChoiceKind::Primary;
  const compat::AuxiliaryModelChoice* exact = nullptr;
  if (task_preference) {
    const auto kind = task_preference->model.kind;
    if (kind == compat::AuxiliaryModelChoiceKind::Primary || kind == compat::AuxiliaryModelChoiceKind::Auxiliary) {
      source = kind;
    } else if (kind == compat::AuxiliaryModelChoiceKind::Exact) {
      source = kind;
      exact = &task_preference->model;
    }
  }

  // 2) 共享行 model 只有 automatic 或显式路由；任务选 auxiliary 时才消费它。
  compat::AuxiliaryModelRoute target;
  bool have_target = false;
  if (source == compat::AuxiliaryModelChoiceKind::Exact && exact) {
    target = {exact->provider, exact->model};
    have_target = true;
  } else if (source == compat::AuxiliaryModelChoiceKind::Auxiliary) {
    const bool shared_exact = shared.model.kind == compat::AuxiliaryModelChoiceKind::Exact;
    if (shared_exact) {
      target = {shared.model.provider, shared.model.model};
      have_target = !target.provider.empty() && !target.model.empty();
    } else if (auto candidate = firstAvailableCandidate(shared, providers); candidate.has_value()) {
      target = *candidate;
      have_target = true;
    }
  }
  if (!have_target) {
    if (!primary.has_value()) return unavailableSelection();
    target = *primary;
    have_target = true;
  }
  if (target.provider.empty() || target.model.empty()) return unavailableSelection();

  // 3) 推理等级策略：inherit 仅在“任务默认 inherit、选 auxiliary 且任务未显式覆盖等级”时继承共享等级。
  const std::optional<std::string> explicit_effort =
      task_preference ? task_preference->reasoning_effort : std::nullopt;
  const bool inherit = source == compat::AuxiliaryModelChoiceKind::Auxiliary && !descriptor.default_lowest &&
                       !explicit_effort.has_value();
  const std::optional<std::string> requested_effort = inherit ? shared.reasoning_effort : explicit_effort;

  // 4) 发前按已加载模型能力校验：显式等级不支持必须报错；继承等级不支持按上游 warn 后回退。
  std::optional<std::string> resolved_effort;
  const std::optional<compat::ModelDefinition> definition =
      providers ? providers->findModelDefinition(target.provider, target.model) : std::nullopt;
  if (providers && requested_effort.has_value()) {
    if (supportsEffort(definition ? &*definition : nullptr, *requested_effort)) {
      resolved_effort = *requested_effort;
    } else {
      const std::string message = descriptor.id + ": " + target.provider + "/" + target.model +
                                  " does not support reasoning effort \"" + *requested_effort + "\"";
      if (!inherit) {
        return Error::make(ErrorDomain::Llm, "UNSUPPORTED_REASONING_EFFORT", message);
      }
      if (warn) warn(message);
      else log::warn("auxiliary-model", message);
    }
  } else if (!providers && requested_effort.has_value()) {
    // 无提供方目录时无法判断能力，保留配置以便宿主实际路由处理。
    resolved_effort = *requested_effort;
  }
  if (!resolved_effort.has_value() && descriptor.default_lowest && definition.has_value() &&
      definition->has_reasoning_efforts && !definition->reasoning_efforts.empty()) {
    resolved_effort = definition->reasoning_efforts.front().first;
  }

  AuxiliarySelection selection;
  selection.provider = target.provider;
  selection.model = target.model;
  selection.reasoning_effort = std::move(resolved_effort);
  return selection;
}

AuxiliaryModelService::AuxiliaryModelService(std::shared_ptr<compat::ConfigStore> config_store,
                                             std::shared_ptr<ProviderRegistry> providers)
    : config_store_(std::move(config_store)), providers_(std::move(providers)) {}

const std::vector<AuxiliaryTaskDescriptor>& AuxiliaryModelService::list() const {
  return auxiliaryTaskDescriptors();
}

Result<AuxiliarySelection> AuxiliaryModelService::resolve(
    std::string_view task_id, const std::optional<compat::AuxiliaryModelRoute>& primary) const {
  const AuxiliaryTaskDescriptor* descriptor = findAuxiliaryTaskDescriptor(task_id);
  if (!descriptor) {
    return Error::make(ErrorDomain::Internal, "AUXILIARY_TASK_UNKNOWN",
                       "Unknown auxiliary task \"" + std::string(task_id) + "\"");
  }
  compat::AuxiliaryModelSettings settings;
  if (config_store_) settings = config_store_->auxiliarySettings();
  const compat::AuxiliaryModelTaskConfig* preference = nullptr;
  if (const auto it = settings.tasks.find(std::string(task_id)); it != settings.tasks.end()) {
    preference = &it->second;
  }
  return resolveAuxiliaryTask(settings.shared, preference, *descriptor, primary, providers_.get());
}

AutomaticPreview AuxiliaryModelService::previewAutomatic(const AuxiliaryCatalog& catalog) const {
  compat::AuxiliaryModelSharedConfig shared;
  if (config_store_) shared = config_store_->auxiliarySettings().shared;
  return previewAutomaticRoute(shared, catalog);
}

AutomaticPreview AuxiliaryModelService::previewAutomaticFromLoadedModels() const {
  AuxiliaryCatalog catalog;
  if (providers_) {
    for (const auto& info : providers_->listProviders()) {
      std::vector<std::string> ids;
      ids.reserve(info.models.size());
      for (const auto& model : info.models) ids.push_back(model.id);
      catalog[info.id] = std::move(ids);
    }
  }
  return previewAutomatic(catalog);
}

}  // namespace dsh::llm
