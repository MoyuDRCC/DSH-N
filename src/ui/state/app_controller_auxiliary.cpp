#include "ui/state/app_controller.h"

#include "base/utf.h"
#include "llm/auxiliary_model.h"

#include <algorithm>

namespace dsh::ui {

namespace {

AuxiliaryWriteOutcome classifyAuxiliaryError(const Error& error) {
  if (error.code == "CONFLICT") return {AuxiliaryWriteKind::Conflict, error.message};
  if (error.code.starts_with("INVALID_AUXILIARY_")) return {AuxiliaryWriteKind::Refused, error.message};
  return {AuxiliaryWriteKind::Unconfirmed, error.message};
}

}  // namespace

AuxiliaryUiSnapshot AppController::auxiliaryUiSnapshot() const {
  AuxiliaryUiSnapshot out;
  out.version = auxiliary_ui_version_.load(std::memory_order_acquire);
  if (!plugin_mgr_ || !config_store_ || !plugin_mgr_->services().get<llm::AuxiliaryModelService>()) return out;
  out.available = true;
  if (!shared_reload_error_.empty()) {
    out.error = shared_reload_error_;
    out.writable = false;
    return out;
  }
  const compat::AuxiliaryRowsSnapshot rows = config_store_->auxiliaryRowsSnapshot();
  out.shared = rows.settings.shared;
  out.shared_revision = rows.shared_revision;
  out.shared_model = rows.settings.shared.model;
  out.shared_reasoning_effort = rows.settings.shared.reasoning_effort;
  out.primary_default = {config_.default_provider, config_.default_model};
  if (!providers_) {
    out.catalog_error = "Provider directory is unavailable";
    out.writable = false;
    return out;
  }

  const auto infos = providers_->listProviders();
  if (infos.empty()) {
    out.catalog_error = "Provider directory is unavailable";
    out.writable = false;
    return out;
  }

  // 目录直接取 ProviderRegistry 的实时列表：不经过 modelProviderGroups 的伪组/重复显示名。
  llm::AuxiliaryCatalog automatic_catalog;
  for (const auto& info : infos) {
    std::vector<std::string> ids;
    ids.reserve(info.models.size());
    for (const auto& model : info.models) ids.push_back(model.id);
    automatic_catalog[info.id] = std::move(ids);
  }
  const llm::AutomaticPreview automatic = llm::previewAutomaticRoute(rows.settings.shared, automatic_catalog);
  switch (automatic.kind) {
    case llm::AutomaticPreview::Kind::Route:
      out.automatic_kind = AuxiliaryUiSnapshot::AutomaticKind::Route;
      out.automatic_provider = automatic.provider;
      out.automatic_model = automatic.model;
      break;
    case llm::AutomaticPreview::Kind::Blocked:
      out.automatic_kind = AuxiliaryUiSnapshot::AutomaticKind::Blocked;
      break;
    default:
      out.automatic_kind = AuxiliaryUiSnapshot::AutomaticKind::Primary;
      break;
  }

  // 候选顺序：账号 -> 官方 -> 其他（保持注册表内相对顺序），空模型提供方不成组。
  auto add_group = [&](const llm::ProviderInfo& info) {
    if (info.models.empty()) return;
    AuxiliaryUiProviderGroup group;
    group.id = info.id;
    group.name = info.display_name.empty() ? info.id : info.display_name;
    for (const auto& model : info.models) {
      AuxiliaryUiModel item;
      item.id = model.id;
      item.name = model.name.empty() ? model.id : model.name;
      if (model.has_reasoning_efforts) {
        for (const auto& [level, wire] : model.reasoning_efforts) {
          (void)wire;
          item.efforts.push_back({level, level});
        }
      }
      group.models.push_back(std::move(item));
    }
    out.groups.push_back(std::move(group));
  };
  auto find_info = [&](std::string_view id) -> const llm::ProviderInfo* {
    for (const auto& info : infos) {
      if (info.id == id) return &info;
    }
    return nullptr;
  };
  for (const char* id : {"deepseek-account", "deepseek-official"}) {
    if (const auto* info = find_info(id)) add_group(*info);
  }
  for (const auto& info : infos) {
    if (info.id == "deepseek-account" || info.id == "deepseek-official") continue;
    add_group(info);
  }

  for (const auto& descriptor : llm::auxiliaryTaskDescriptors()) {
    AuxiliaryUiTask task;
    task.id = descriptor.id;
    task.ns = descriptor.settings_ns;
    task.label_en = descriptor.label_en;
    task.label_zh = descriptor.label_zh;
    task.notice = descriptor.notice;
    task.owner_plugin = descriptor.owner_plugin;
    task.default_auxiliary = descriptor.default_auxiliary;
    task.default_lowest = descriptor.default_lowest;
    const auto it = rows.settings.tasks.find(descriptor.id);
    const compat::AuxiliaryModelTaskConfig* config = it == rows.settings.tasks.end() ? nullptr : &it->second;
    task.model = config ? config->model : compat::AuxiliaryModelChoice{};
    task.reasoning_effort = config ? config->reasoning_effort : std::nullopt;
    task.revision = compat::auxiliaryRowRevision(descriptor.settings_ns, rows.settings.shared, config);
    out.tasks.push_back(std::move(task));
  }
  out.writable = out.error.empty() && out.catalog_error.empty();
  return out;
}

AuxiliaryWriteOutcome AppController::saveAuxiliaryRow(std::string_view ns,
                                                     const compat::AuxiliaryRowEdit& edit,
                                                     std::string_view expected_revision) {
  if (!config_store_) return {AuxiliaryWriteKind::Unconfirmed, "Auxiliary model settings are unavailable"};
  auto result = config_store_->mutateAuxiliaryRow(ns, edit, expected_revision);
  if (!result) return classifyAuxiliaryError(result.error());
  config_.auxiliary_model = result.value().settings.shared;
  config_.auxiliary_tasks = result.value().settings.tasks;
  bumpAuxiliaryUiVersion();
  notifyUiChanged();
  return {AuxiliaryWriteKind::Written, {}};
}

void AppController::saveAuxiliaryRowAsync(std::string ns,
                                         compat::AuxiliaryRowEdit edit,
                                         std::string expected_revision,
                                         std::function<void(AuxiliaryWriteOutcome)> on_done) {
  if (!config_store_) {
    if (on_done) on_done({AuxiliaryWriteKind::Unconfirmed, "Auxiliary model settings are unavailable"});
    return;
  }
  // 写入占住持久化通道：期间其他 UI 保存延后到 aux 结果落地，避免旧 config_ 快照覆盖刚写入的行。
  auxiliary_write_pending_.fetch_add(1, std::memory_order_acq_rel);
  auto self = shared_from_this();
  auto store = config_store_;
  persist_strand_->post([self, store, ns = std::move(ns), edit = std::move(edit),
                         expected_revision = std::move(expected_revision), on_done = std::move(on_done)]() mutable {
    auto result = store->mutateAuxiliaryRow(ns, edit, expected_revision);
    AuxiliaryWriteOutcome outcome = result ? AuxiliaryWriteOutcome{AuxiliaryWriteKind::Written, {}}
                                            : classifyAuxiliaryError(result.error());
    self->postUi([self, result = std::move(result), outcome, on_done = std::move(on_done)]() mutable {
      if (result) {
        // 采用 Host 最新快照：多行先后写入或外部重载时，不让延迟响应退回旧 revision。
        const auto rows = self->config_store_->auxiliaryRowsSnapshot();
        self->config_.auxiliary_model = rows.settings.shared;
        self->config_.auxiliary_tasks = rows.settings.tasks;
        self->bumpAuxiliaryUiVersion();
      }
      self->auxiliary_write_pending_.fetch_sub(1, std::memory_order_acq_rel);
      if (self->auxiliary_config_resave_needed_ &&
          self->auxiliary_write_pending_.load(std::memory_order_acquire) == 0) {
        self->auxiliary_config_resave_needed_ = false;
        self->persistConfigAsync();
      }
      if (on_done) on_done(outcome);
      self->notifyUiChanged();
    }, el::PostScope::Recompose);
  });
}

std::string AppController::reloadAuxiliary() {
  if (!config_store_ || !providers_) return "Auxiliary model settings are unavailable";
  if (pending_config_saves_.load(std::memory_order_acquire) > 0 ||
      auxiliary_write_pending_.load(std::memory_order_acquire) > 0) {
    return "Settings are still being saved; retry shortly";
  }
  // 先走共享配置的外部变更重载（设置与目录配对刷新）；重读失败时保持旧快照并返回错误。
  shared_reload_error_.clear();
  syncExternalSharedConfigIfNeeded();
  if (!shared_reload_error_.empty()) return shared_reload_error_;
  if (providers_->listProviders().empty()) return "Provider directory is unavailable";
  bumpAuxiliaryUiVersion();
  notifyUiChanged();
  return {};
}

}  // namespace dsh::ui
