#include "ui/state/app_controller.h"

#include "agent/agent_loop.h"
#include "agent/preset_registry.h"
#include "agent/session_manager.h"
#include "agent/multi/team_service.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "compat/zip_archive.h"
#include "exec/world/world_registry.h"
#include "plugin/builtins/connectors_service.h"
#include "plugin/services/mcp_manager_service.h"
#include "ui/state/connectors_controller.h"
#include "ui/views/plugins/cua_pip_window.h"
#include "llm/provider_catalog.h"

#include <algorithm>
#include <chrono>

namespace dsh::ui {

void AppController::rebuildModelAndEffortOptions() {
  if (connectors_ctrl_) connectors_ctrl_->syncLanguage(isEnglish());
  model_select_options_.clear();
  const auto all_providers = providers_->listProviders();
  bool current_found = false;
  const auto cur_sel = activeModelSelection();
  const std::string cur_key = cur_sel.provider + "|" + cur_sel.model;

  for (const auto& pi : all_providers) {
    const std::string tag = pi.display_name.empty() ? pi.id : pi.display_name;
    for (const auto& m : pi.models) {
      el::ui::SelectOption opt;
      const std::string val = pi.id + "|" + m.id;
      if (val == cur_key) current_found = true;
      const std::string disp = tag + " · " + (m.name.empty() ? m.id : m.name);
      opt.label = utf::utf8ToWide(disp);
      opt.value = utf::utf8ToWide(val);
      model_select_options_.push_back(std::move(opt));
    }
  }
  if (!current_found && !cur_sel.provider.empty() && !cur_sel.model.empty()) {
    el::ui::SelectOption opt;
    opt.label = utf::utf8ToWide(cur_sel.provider + " · " + cur_sel.model);
    opt.value = utf::utf8ToWide(cur_key);
    model_select_options_.insert(model_select_options_.begin(), std::move(opt));
  }

  effort_select_options_.clear();
  auto mdef = providers_->findModelDefinition(cur_sel.provider, cur_sel.model);
  if (mdef && mdef->reasoning_efforts_specified && !mdef->has_reasoning_efforts) {
    // 显式关闭推理等级时保持为空，避免回落到默认档位
  } else if (mdef && !mdef->reasoning_efforts.empty()) {
    for (const auto& [lvl, _] : mdef->reasoning_efforts) {
      el::ui::SelectOption eo;
      eo.value = utf::utf8ToWide(lvl);
      if (lvl == "off") eo.label = std::wstring(tr(L"思考: 关", L"Reasoning: Off"));
      else if (lvl == "minimal") eo.label = std::wstring(tr(L"思考: 极简", L"Reasoning: Minimal"));
      else if (lvl == "low") eo.label = std::wstring(tr(L"思考: 低", L"Reasoning: Low"));
      else if (lvl == "medium") eo.label = std::wstring(tr(L"思考: 中", L"Reasoning: Medium"));
      else if (lvl == "high") eo.label = std::wstring(tr(L"思考: 高", L"Reasoning: High"));
      else if (lvl == "xhigh") eo.label = std::wstring(tr(L"思考: 超高", L"Reasoning: XHigh"));
      else if (lvl == "max") eo.label = std::wstring(tr(L"思考: 极高", L"Reasoning: Max"));
      else eo.label = std::wstring(tr(L"思考: ", L"Reasoning: ")) + eo.value;
      effort_select_options_.push_back(std::move(eo));
    }
  } else if (cur_sel.provider == "deepseek" || cur_sel.provider == "deepseek-official" ||
             cur_sel.provider == "deepseek-account" || cur_sel.provider.starts_with("deepseek")) {
    // DeepSeek 思考强度档位：off / low / high / max
    effort_select_options_ = {
        {std::wstring(tr(L"思考: 关", L"Reasoning: Off")), L"off"},
        {std::wstring(tr(L"思考: 低", L"Reasoning: Low")), L"low"},
        {std::wstring(tr(L"思考: 高", L"Reasoning: High")), L"high"},
        {std::wstring(tr(L"思考: 极高", L"Reasoning: Max")), L"max"},
    };
  } else {
    effort_select_options_ = {
        {std::wstring(tr(L"思考: 关", L"Reasoning: Off")), L"off"},
        {std::wstring(tr(L"思考: 低", L"Reasoning: Low")), L"low"},
        {std::wstring(tr(L"思考: 中", L"Reasoning: Medium")), L"medium"},
        {std::wstring(tr(L"思考: 高", L"Reasoning: High")), L"high"},
    };
  }
}

std::vector<ModelProviderGroupView> AppController::modelProviderGroups() const {
  std::vector<ModelProviderGroupView> groups;
  if (!providers_) return groups;
  const auto all_providers = providers_->listProviders();
  const auto cur_sel = activeModelSelection();
  bool current_found = false;
  for (const auto& pi : all_providers) {
    if (pi.models.empty()) continue;
    ModelProviderGroupView g;
    g.provider_id = pi.id;
    if (pi.id == "deepseek-account" || pi.id == "deepseek-official") {
      g.provider_name = std::wstring(tr(L"DeepSeek 官方", L"DeepSeek Official"));
    } else {
      g.provider_name = utf::utf8ToWide(pi.display_name.empty() ? pi.id : pi.display_name);
    }
    const bool en = isEnglish();
    for (const auto& m : pi.models) {
      if (pi.id == cur_sel.provider && m.id == cur_sel.model) current_found = true;
      std::wstring b_text;
      std::string b_tone;
      if (m.badge.has_value() && !m.badge->empty()) {
        const std::string resolved = m.badge->resolve(en);
        if (!resolved.empty()) {
          b_text = utf::utf8ToWide(resolved);
          b_tone = m.badge->tone;
        }
      }
      g.models.push_back({pi.id, m.id, utf::utf8ToWide(m.name.empty() ? m.id : m.name),
                          std::move(b_text), std::move(b_tone)});
    }
    groups.push_back(std::move(g));
  }
  if (!current_found && !cur_sel.provider.empty() && !cur_sel.model.empty()) {
    ModelProviderGroupView g;
    g.provider_id = cur_sel.provider;
    g.provider_name = utf::utf8ToWide(cur_sel.provider);
    g.models.push_back({cur_sel.provider, cur_sel.model, utf::utf8ToWide(cur_sel.model)});
    groups.insert(groups.begin(), std::move(g));
  }
  return groups;
}

void AppController::addOrUpdateCustomProvider(compat::ModelRouteProfile profile) {
  if (profile.provider_id.empty()) return;
  if (profile.display_name.empty()) profile.display_name = profile.provider_id;
  if (profile.protocol.empty()) profile.protocol = "openai-completions";
  if (const auto* spec = llm::findBuiltinProviderSpec(profile.provider_id);
      spec != nullptr && !profile.models_overridden) {
    for (const auto& [model_id, ignored] : profile.model_overrides) {
      const std::string error = llm::modelOverrideCatalogError(*spec, model_id);
      if (!error.empty()) {
        showSidebarToast(utf::utf8ToWide(error), ToastTone::Warning);
        return;
      }
    }
  }

  bool replaced = false;
  for (auto& p : config_.custom_providers) {
    if (p.provider_id == profile.provider_id) {
      // 保留设置页 UI 未暴露的高级路由字段（如 cordis.patch.yml 配置的 compat / thinking_format / request_image_max_dimension）
      if (profile.thinking_format.empty() && !p.thinking_format.empty()) {
        profile.thinking_format = p.thinking_format;
      }
      if (profile.compat.isDefault() && !p.compat.isDefault()) {
        profile.compat = p.compat;
      }
      if (profile.request_image_max_dimension <= 0 && p.request_image_max_dimension > 0) {
        profile.request_image_max_dimension = p.request_image_max_dimension;
      }
      p = profile;
      replaced = true;
      break;
    }
  }
  if (!replaced) config_.custom_providers.push_back(profile);
  providers_->loadFromConfig(config_);
  rebuildModelAndEffortOptions();
  showSidebarToast(std::wstring(tr(L"已保存模型提供商: ", L"Saved model provider: ")) +
                       utf::utf8ToWide(profile.provider_id),
                   ToastTone::Success);
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::removeCustomProvider(const std::string& provider_id, bool also_remove_credential) {
  std::string cred_ref_to_remove;
  auto& list = config_.custom_providers;
  for (const auto& p : list) {
    if (p.provider_id == provider_id && also_remove_credential && !p.api_key_env.empty()) {
      cred_ref_to_remove = p.api_key_env;
      break;
    }
  }
  list.erase(std::remove_if(list.begin(), list.end(),
                            [&](const compat::ModelRouteProfile& p) { return p.provider_id == provider_id; }),
             list.end());
  // 凭证仍被内置 DeepSeek 或其他自定义提供商引用时禁止误删
  if (!cred_ref_to_remove.empty()) {
    bool still_used = (cred_ref_to_remove == "DEEPSEEK_API_KEY");
    for (const auto& p : list) {
      if (p.api_key_env == cred_ref_to_remove) {
        still_used = true;
        break;
      }
    }
    if (still_used) cred_ref_to_remove.clear();
  }
  providers_->unregisterProvider(provider_id);
  providers_->loadFromConfig(config_);
  // 若被删除的是默认或当前/暂存会话使用的提供商，统一回退到官方 DeepSeek 及其首个有效模型
  auto resolveFallbackSelection = [&]() {
    llm::ModelSelection fb;
    fb.provider = "deepseek-official";
    fb.model = "deepseek-flash";
    for (const auto& pi : providers_->listProviders()) {
      if (pi.id == "deepseek-official" && !pi.models.empty()) {
        fb.model = pi.models.front().id;
        fb.max_tokens = pi.models.front().max_tokens;
        break;
      }
    }
    fb.reasoning_effort = config_.default_reasoning_effort.empty() ? "high" : config_.default_reasoning_effort;
    return fb;
  };
  const bool def_hit = (config_.default_provider == provider_id);
  const bool active_hit =
      active_session_model_selection_.has_value() && active_session_model_selection_->provider == provider_id;
  const bool staged_hit =
      staged_model_selection_.has_value() && staged_model_selection_->provider == provider_id;
  if (def_hit || active_hit || staged_hit) {
    const llm::ModelSelection fb = resolveFallbackSelection();
    if (def_hit) {
      config_.default_provider = fb.provider;
      config_.default_model = fb.model;
      config_.default_reasoning_effort = fb.reasoning_effort;
      if (session_mgr_) {
        auto def = session_mgr_->defaultAgentOptions();
        def.selection = fb;
        session_mgr_->setDefaultAgentOptions(std::move(def));
      }
    }
    if (active_hit) active_session_model_selection_ = fb;
    if (staged_hit) staged_model_selection_ = fb;
  }
  rebuildModelAndEffortOptions();
  if (!cred_ref_to_remove.empty()) {
    unsetCredentialRef(std::move(cred_ref_to_remove));
  }
  showSidebarToast(std::wstring(tr(L"已移除模型提供商: ", L"Removed model provider: ")) +
                       utf::utf8ToWide(provider_id),
                   ToastTone::Neutral);
  notifyUiChanged();
  persistConfigAsync();
}

bool AppController::isActiveTurnUsingAccount() const noexcept {
  if (!isAgentRunning() || !providers_) return false;
  return providers_->routeUsesAccountBilling(activeModelSelection().provider);
}

bool AppController::needsOnboardingSetup() const {
  if (account_ctrl_->snapshot().signed_in) return false;
  if (account_ctrl_->describeCredentialRef("DEEPSEEK_API_KEY").configured) return false;
  for (const auto& p : config_.custom_providers) {
    if (!p.api_key_env.empty() && account_ctrl_->describeCredentialRef(p.api_key_env).configured) {
      return false;
    }
  }
  return true;
}

void AppController::dismissQuotaNotice() {
  if (!quota_notice_.visible || quota_notice_.dismissed) return;
  quota_notice_.dismissed = true;
  notifyUiChanged();
}

void AppController::markTrayNoticeShown() {
  if (config_.tray_notice_shown) return;
  config_.tray_notice_shown = true;
  persistConfigAsync();
}

// 启动时扫描 $DSH_HOME/crashes 近期 .dmp 崩溃转储，非零时在聊天顶区展示诊断横幅
void AppController::scanCrashDumpsOnStartup() {
  crash_dump_count_ = 0;
  crash_banner_dismissed_ = false;
  const auto crash_dir = dsh_home_ / "crashes";
  std::error_code ec;
  if (!std::filesystem::is_directory(crash_dir, ec) || ec) return;
  const auto now_ft = std::filesystem::file_time_type::clock::now();
  for (auto it = std::filesystem::directory_iterator(crash_dir, ec);
       !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
    std::error_code entry_ec;
    if (!it->is_regular_file(entry_ec) || entry_ec) continue;
    auto ext = it->path().extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext != ".dmp" && ext != ".crash" && ext != ".txt") continue;
    const auto mtime = it->last_write_time(entry_ec);
    if (!entry_ec && (now_ft - mtime) <= std::chrono::hours(24 * 7)) {
      ++crash_dump_count_;
    }
  }
}

void AppController::dismissCrashBanner() {
  crash_banner_dismissed_ = true;
  notifyUiChanged();
}

void AppController::openCrashDumpFolder() {
  const auto crash_dir = dsh_home_ / "crashes";
  std::error_code ec;
  std::filesystem::create_directories(crash_dir, ec);
  openExternalPath(crash_dir.wstring());
}

void AppController::exportCrashDiagnosticZip() {
  const auto crash_dir = dsh_home_ / "crashes";
  std::error_code ec;
  if (!std::filesystem::is_directory(crash_dir, ec) || ec) {
    showSidebarToast(std::wstring(tr(L"未找到崩溃转储目录", L"Crash dump folder not found")),
                     ToastTone::Warning);
    return;
  }
  el::ui::FileDialogOptions opt;
  opt.mode = el::ui::FileDialogMode::SaveFile;
  opt.multiple = false;
  opt.title = std::wstring(tr(L"导出崩溃诊断包", L"Export Crash Diagnostic Bundle"));
  opt.defaultName = L"dsh-crash-diagnostics.zip";
  opt.filters = {{L"ZIP Archive (*.zip)", L"zip"}};
  auto chosen = el::ui::showFileDialog(opt);
  if (chosen.empty() || chosen.front().empty()) return;

  const std::filesystem::path dst_zip(chosen.front());
  showSidebarToast(std::wstring(tr(L"正在打包崩溃诊断包…", L"Packaging crash diagnostics…")),
                   ToastTone::Neutral);
  auto self = shared_from_this();
  pool_.post([self, crash_dir, dst_zip]() {
    auto res = compat::packDirectoryToZip(crash_dir, dst_zip);
    const bool ok = static_cast<bool>(res);
    const std::string err = ok ? std::string{} : res.error().message;
    self->postUi([self, ok, err]() {
      if (!ok) {
        self->showSidebarToast(
            std::wstring(self->tr(L"导出崩溃诊断包失败: ", L"Failed to export crash diagnostics: ")) +
                utf::utf8ToWide(err),
            ToastTone::Warning);
        return;
      }
      self->showSidebarToast(std::wstring(self->tr(L"崩溃诊断包已导出", L"Crash diagnostic bundle exported")),
                             ToastTone::Success);
    }, el::PostScope::Recompose);
  });
}

void AppController::openAccountSignInModal(bool auto_start) {
  account_ctrl_->openSignInModal(auto_start, config_.language);
  notifyUiChanged();
}

void AppController::closeAccountSignInModal() {
  account_ctrl_->closeSignInModal();
  notifyUiChanged();
}

void AppController::startAccountSignIn(bool auto_open_browser) {
  account_ctrl_->startSignIn(auto_open_browser, config_.language);
  notifyUiChanged();
}

void AppController::cancelAccountSignIn() {
  account_ctrl_->cancelSignIn();
}

void AppController::reopenAccountAuthorizeBrowser() {
  account_ctrl_->reopenAuthorizeBrowser(isEnglish());
  notifyUiChanged();
}

void AppController::copyAccountAuthorizeLink() {
  const auto& url = account_ctrl_->snapshot().authorize_url;
  if (!url.empty()) {
    copyToClipboard(utf::utf8ToWide(url));
    showSidebarToast(std::wstring(tr(L"已复制登录链接到剪贴板", L"Copied sign-in link to clipboard")),
                     ToastTone::Success);
    notifyUiChanged();
  }
}

void AppController::refreshAccountDetails() {
  account_ctrl_->refreshDetails(config_.language, app_stop_.get_token());
}

void AppController::dismissAccountNotificationUi(const std::string& notification_id) {
  account_ctrl_->dismissNotification(notification_id, config_.language, app_stop_.get_token());
  notifyUiChanged();
}

void AppController::reportAccountNotificationCtaClickedUi(const std::string& notification_id) {
  account_ctrl_->reportNotificationCtaClicked(notification_id, config_.language, app_stop_.get_token());
}

void AppController::requestAccountSignOut() {
  if (account_ctrl_->requestSignOut()) {
    notifyUiChanged();
  }
}

void AppController::setSignOutModalOpen(bool open) {
  account_ctrl_->setSignOutModalOpen(open);
  notifyUiChanged();
}

void AppController::confirmAccountSignOut() {
  if (isActiveTurnUsingAccount()) {
    stopActiveTurn();
  }
  account_ctrl_->confirmSignOut(config_.language, app_stop_.get_token());
  notifyUiChanged();
}

void AppController::openPlatformWebPath(std::string_view path) {
  account_ctrl_->openPlatformWebPath(path, isEnglish());
  notifyUiChanged();
}

void AppController::saveCredentialRef(std::string ref, std::string secret) {
  auto self = shared_from_this();
  pool_.post([self, ref = std::move(ref), secret = std::move(secret)]() mutable {
    auto res = self->cred_store_->setRef(ref, secret);
    secureWipeMemory(secret.data(), secret.size());
    if (self->account_ctrl_) self->account_ctrl_->invalidateCredentialCache(ref);
    if (res && self->plugin_mgr_) {
      if (auto mcp = self->plugin_mgr_->services().get<plugin::McpManagerService>()) {
        mcp->notifyCredentialRefUpdated(ref);
      }
    }
    auto refs = self->cred_store_->listManagedRefs();
    self->postUi([self, res, refs]() {
      if (res) {
        if (refs) self->managed_cred_refs_ = refs.value();
        self->showSidebarToast(std::wstring(self->tr(L"API 密钥已安全保存", L"API key saved securely")),
                               ToastTone::Success);
      } else {
        self->showSidebarToast(
            std::wstring(self->tr(L"保存凭据失败: ", L"Failed to save credential: ")) +
                utf::utf8ToWide(res.error().message),
            ToastTone::Warning);
      }
    }, el::PostScope::Recompose);
  });
}

void AppController::unsetCredentialRef(std::string ref) {
  if (ref.empty() || !cred_store_) return;
  auto self = shared_from_this();
  pool_.post([self, ref = std::move(ref)]() {
    auto res = self->cred_store_->unsetRef(ref);
    if (self->account_ctrl_) self->account_ctrl_->invalidateCredentialCache(ref);
    if (res && self->plugin_mgr_) {
      if (auto mcp = self->plugin_mgr_->services().get<plugin::McpManagerService>()) {
        mcp->notifyCredentialRefUpdated(ref);
      }
    }
    auto refs = self->cred_store_->listManagedRefs();
    self->postUi([self, res, refs]() {
      if (res) {
        if (refs) self->managed_cred_refs_ = refs.value();
        self->showSidebarToast(std::wstring(self->tr(L"已清除已保存的 API 密钥", L"Cleared saved API key")),
                               ToastTone::Neutral);
      } else {
        self->showSidebarToast(
            std::wstring(self->tr(L"清除密钥失败: ", L"Failed to clear API key: ")) +
                utf::utf8ToWide(res.error().message),
            ToastTone::Warning);
      }
    }, el::PostScope::Recompose);
  });
}

void AppController::saveDeepSeekOfficialSettings(
    std::string base_url,
    bool models_overridden,
    std::vector<compat::ModelDefinition> models,
    compat::RetryPolicyConfig retry_policy) {
  config_.deepseek_base_url = std::move(base_url);
  config_.deepseek_models_overridden = models_overridden;
  config_.deepseek_models = models_overridden ? std::move(models) : std::vector<compat::ModelDefinition>{};
  config_.deepseek_retry_policy = std::move(retry_policy);
  // 原位热更新现有 ProviderRegistry，保持 PluginManager、内置工具与后台作业持有的共享引用一致
  providers_->loadFromConfig(config_);
  rebuildModelAndEffortOptions();
  showSidebarToast(std::wstring(tr(L"已保存 DeepSeek 模型设置", L"Saved DeepSeek settings")), ToastTone::Success);
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::discoverProviderModelsAsync(
    std::string base_url,
    std::string protocol,
    std::string api_key_or_ref,
    bool is_raw_key,
    std::function<void(Result<std::vector<compat::ModelDefinition>>)> on_done) {
  account_ctrl_->discoverProviderModelsAsync(
      std::move(base_url), std::move(protocol), std::move(api_key_or_ref),
      is_raw_key, app_stop_.get_token(), std::move(on_done));
}

bool AppController::isPlanModeAllowed() const {
  const std::string cur_p = active_session_id_.empty() ? heroSelectedPreset() : active_session_preset_id_;
  if (auto desc = agent::AgentPresetRegistry::shared().find(cur_p); desc.has_value() && !desc->isBroken()) {
    return desc->allow_plan_mode;
  }
  return true;
}

bool AppController::isPlanModeAllowedForSession(std::string_view session_id) const {
  if (session_id.empty() || session_id == active_session_id_) return isPlanModeAllowed();
  std::string preset;
  if (auto live = findLiveAgentFor(session_id)) {
    preset = live->options().preset;
  }
  if (preset.empty()) {
    for (const auto& r : sessions_) {
      if (r.id == session_id) {
        preset = r.agent_preset;
        break;
      }
    }
  }
  if (preset.empty()) preset = defaultAgentPreset();
  if (auto desc = agent::AgentPresetRegistry::shared().find(preset); desc.has_value() && !desc->isBroken()) {
    return desc->allow_plan_mode;
  }
  return true;
}

std::string AppController::defaultAgentPreset() const {
  return agent::AgentPresetRegistry::shared().resolveEffectiveDefault(
      config_.default_agent_preset, config_.show_code_work_view, config_.legacy_enabled.value_or(false),
      config_.deployment_agent_preset, config_.chat_enabled.value_or(false));
}

std::string AppController::heroSelectedPreset() const {
  const bool chat_is_default = defaultAgentPreset() == "chat";
  const bool chat_visible = config_.chat_enabled.value_or(false) || chat_is_default;
  if (staged_preset_id_.has_value() &&
      agent::AgentPresetRegistry::shared().isOffered(*staged_preset_id_, config_.show_code_work_view,
                                                      config_.legacy_enabled.value_or(false), chat_visible,
                                                      chat_is_default)) {
    return *staged_preset_id_;
  }
  return defaultAgentPreset();
}

std::wstring AppController::presetDisplayLabel(std::string_view preset_id) const {
  return utf::utf8ToWide(agent::AgentPresetRegistry::shared().displayName(preset_id, isEnglish()));
}

std::wstring AppController::presetDisplayDescription(std::string_view preset_id) const {
  return utf::utf8ToWide(agent::AgentPresetRegistry::shared().displayDescription(preset_id, isEnglish()));
}

void AppController::reloadAgentPresets() {
  agent::AgentPresetRegistry::shared().reloadUserPresets(dsh_home_);
}

void AppController::setDefaultAgentPreset(std::string preset_id) {
  const auto& reg = agent::AgentPresetRegistry::shared();
  const std::string norm = agent::AgentPresetRegistry::normalizePresetId(preset_id);
  auto desc = reg.find(norm);
  if (!desc.has_value() || desc->isBroken()) {
    const std::wstring reason_w = desc ? utf::utf8ToWide(desc->broken_reason)
                                       : std::wstring(tr(L"预设不存在", L"Preset not found"));
    showSidebarToast(
        (isEnglish() ? (L"Cannot enable preset '" + utf::utf8ToWide(norm) + L"': ")
                     : (L"无法启用预设 '" + utf::utf8ToWide(norm) + L"': ")) +
            reason_w,
        ToastTone::Warning);
    notifyUiChanged();
    return;
  }
  config_.default_agent_preset = desc->id;
  config_.selected_agent_preset = desc->id;
  if (desc->id == "chat" && !config_.chat_enabled.has_value()) config_.chat_enabled = true;
  // 仅同步尚未发消息的空白新会话；已开始对话保留其自身锁定预设以保护 KV Cache
  if (active_session_id_.empty()) {
    staged_preset_id_.reset();
    staged_preset_introduce_ = false;
    active_session_preset_id_ = desc->id;
    if (!desc->allow_plan_mode) plan_mode_ = false;
  }
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setLegacyPresetsEnabled(bool enabled) {
  if (config_.legacy_enabled.has_value() && *config_.legacy_enabled == enabled) return;
  const auto& reg = agent::AgentPresetRegistry::shared();
  if (enabled) {
    // 启用传统模式时把当前有效默认写为显式选择，避免旧 standard 值重新成为默认
    const std::string current = defaultAgentPreset();
    config_.default_agent_preset = current;
    config_.selected_agent_preset = current;
  } else if (staged_preset_id_.has_value()) {
    if (auto d = reg.find(*staged_preset_id_); d.has_value() && d->availability == agent::PresetAvailability::Legacy) {
      staged_preset_id_.reset();
      staged_preset_introduce_ = false;
    }
  }
  config_.legacy_enabled = enabled;
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setChatModeEnabled(bool enabled) {
  // Chat 为当前默认时拒绝关闭，保持配置不变并返回默认保护错误
  if (!enabled && defaultAgentPreset() == "chat") {
    chat_mode_error_ = ChatModeError::DefaultProtected;
    notifyUiChanged();
    return;
  }
  const bool protected_cleared = chat_mode_error_ == ChatModeError::DefaultProtected;
  if (protected_cleared) chat_mode_error_ = ChatModeError::None;
  if (config_.chat_enabled.has_value() && *config_.chat_enabled == enabled) {
    if (protected_cleared) notifyUiChanged();
    return;
  }
  config_.chat_enabled = enabled;
  if (!enabled && staged_preset_id_.value_or("") == "chat" && defaultAgentPreset() != "chat") {
    staged_preset_id_.reset();
    staged_preset_introduce_ = false;
  }
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::stageNextSessionPreset(std::string preset_id) {
  if (!active_session_id_.empty()) return;
  const auto& reg = agent::AgentPresetRegistry::shared();
  const std::string norm = agent::AgentPresetRegistry::normalizePresetId(preset_id);
  auto desc = reg.find(norm);
  if (!desc.has_value() || desc->isBroken()) {
    const std::wstring reason_w = desc ? utf::utf8ToWide(desc->broken_reason)
                                       : std::wstring(tr(L"预设不存在", L"Preset not found"));
    showSidebarToast(
        (isEnglish() ? (L"Cannot switch to '" + utf::utf8ToWide(norm) + L"': ")
                     : (L"无法切换到 '" + utf::utf8ToWide(norm) + L"': ")) +
            reason_w,
        ToastTone::Warning);
    notifyUiChanged();
    return;
  }
  staged_preset_id_ = desc->id;
  if (desc->id == "chat" && !config_.chat_enabled.has_value()) {
    config_.chat_enabled = true;
    persistConfigAsync();
  }
  staged_preset_introduce_ = false;
  if (!desc->allow_plan_mode) plan_mode_ = false;
  notifyUiChanged();
}

bool AppController::isComposerPresetNoticeYielded(std::string_view session_id) const noexcept {
  const std::string key = session_id.empty() ? active_session_id_ : std::string(session_id);
  return !key.empty() && yielded_preset_notice_sessions_.contains(key);
}

bool AppController::shouldShowComposerPresetNotice() const noexcept {
  if (active_session_id_.empty() || loading_active_session_ || active_turn_count_ <= 0) return false;
  if (!active_session_preset_selectable_ || config_.composer_preset_notice_dismissed) return false;
  if (yielded_preset_notice_sessions_.contains(active_session_id_)) return false;
  if (isAgentRunning()) return false;
  if (pendingApproval().has_value() || pendingUserQuestion().has_value()) {
    return false;
  }
  if (active_subagent_lineage_.is_subagent && !active_subagent_lineage_.continuable) return false;
  return true;
}

void AppController::dismissComposerPresetNotice() {
  if (!config_.composer_preset_notice_dismissed) {
    config_.composer_preset_notice_dismissed = true;
    persistConfigAsync();
  }
  notifyUiChanged();
}

void AppController::yieldComposerPresetNotice(std::string session_id) {
  const std::string sid = session_id.empty() ? active_session_id_ : std::move(session_id);
  if (sid.empty()) return;
  if (yielded_preset_notice_sessions_.insert(sid).second) {
    notifyUiChanged();
  }
}

// 为尚未锁定预设的会话（例如导入自官网的对话）选定并落盘 agent-preset/selected
void AppController::selectActiveSessionPreset(std::string preset_id) {
  if (active_session_id_.empty()) {
    stageNextSessionPreset(std::move(preset_id));
    return;
  }
  if (!active_session_preset_selectable_) return;

  const auto& reg = agent::AgentPresetRegistry::shared();
  const std::string norm = agent::AgentPresetRegistry::normalizePresetId(preset_id);
  auto desc = reg.find(norm);
  if (!desc.has_value() || desc->isBroken()) {
    const std::wstring reason_w = desc ? utf::utf8ToWide(desc->broken_reason)
                                       : std::wstring(tr(L"预设不存在", L"Preset not found"));
    showSidebarToast(
        (isEnglish() ? (L"Cannot switch to '" + utf::utf8ToWide(norm) + L"': ")
                     : (L"无法切换到 '" + utf::utf8ToWide(norm) + L"': ")) +
            reason_w,
        ToastTone::Warning);
    return;
  }

  // 用户在输入框内显式选定模式后永久关闭首次引导提示条
  if (!config_.composer_preset_notice_dismissed) {
    config_.composer_preset_notice_dismissed = true;
    persistConfigAsync();
  }

  const std::string chosen = desc->id;
  if (chosen == "chat" && !config_.chat_enabled.has_value()) {
    config_.chat_enabled = true;
    persistConfigAsync();
  }
  const std::string sid = active_session_id_;
  const std::filesystem::path log_path = active_log_path_;
  active_session_preset_id_ = chosen;
  active_session_recorded_preset_ = chosen;
  if (!desc->allow_plan_mode) plan_mode_ = false;
  invalidateCachedTailView(sid);
  notifyUiChanged();

  auto self = shared_from_this();
  sessionStrandFor(sid)->post([self, sid, log_path, chosen]() {
    if (auto live = self->findLiveAgentFor(sid)) {
      (void)live->selectPresetForSession(chosen);
      self->invalidateCachedSessionIndex(log_path);
      return;
    }
    if (log_path.empty() || !self->session_store_) return;
    auto wh = self->session_store_->openForWrite(log_path);
    if (!wh) return;
    compat::SessionEvent ev;
    ev.seq = wh.value().nextSeq();
    ev.time_ms = nowEpochMs();
    ev.type = "agent-preset/selected";
    ev.data = {{"agentPreset", chosen}};
    (void)wh.value().appendEvents({std::move(ev)});
    wh.value().close();
    self->invalidateCachedSessionIndex(log_path);
  });
}

void AppController::startCreatorDraft() {
  reloadAgentPresets();
  if (!agent::AgentPresetRegistry::shared().isHealthySelectable("ptc", config_.show_code_work_view)) {
    showSidebarToast(std::wstring(tr(L"当前配置未提供智能体模式", L"Agent Mode is not available in this configuration")),
                     ToastTone::Warning);
    notifyUiChanged();
    return;
  }
  settings_open_ = false;
  const std::wstring saved_draft = composer_draft_;
  if (!active_session_id_.empty() || active_page_ != MainPage::Chat) {
    createNewSession();
  }
  composer_draft_ = saved_draft;
  active_page_ = MainPage::Chat;
  staged_preset_id_ = "ptc";
  staged_preset_introduce_ = true;
  showSidebarToast(
      std::wstring(tr(L"已进入智能体模式新任务（不改变全局默认预设）", L"Staged Agent Mode for this new task")),
      ToastTone::Neutral);
  notifyUiChanged();
}

void AppController::startCreatePluginDraft() {
  startCreatorDraft();
  if (staged_preset_id_.value_or("") == "ptc" && composer_draft_.empty()) {
    composer_draft_ = std::wstring(tr(
        L"创建一个带左侧栏入口的 DSH 插件。",
        L"Create a DSH plugin with a left sidebar entry."));
    notifyUiChanged();
  }
}

void AppController::syncExternalSharedConfigIfNeeded() {
  // 异步检测双层 cordis.patch.yml 外部变更并驱动 ConnectorsService / McpManagerService 对账
  if (connectors_ctrl_) connectors_ctrl_->checkExternalPatchReload();
  // 存在未落盘的本地异步保存时跳过重载，避免覆盖刚提交但尚未写盘的用户修改
  if (!config_store_ || pending_config_saves_.load(std::memory_order_acquire) > 0) return;

  const compat::NativeUiConfig prev = config_;
  auto reloaded = config_store_->reloadSharedIfModified(config_);
  if (!reloaded) {
    shared_reload_error_ = reloaded.error().message;
    return;
  }
  shared_reload_error_.clear();
  if (!reloaded.value()) return;

  // 1. 主题与语言热更新
  const bool theme_pref_changed = (config_.theme_preference != prev.theme_preference);
  if (theme_pref_changed) {
    applyCurrentThemeToUi();
  } else {
    config_.dark_theme = prev.dark_theme;
  }

  const bool lang_changed = (config_.language != prev.language);
  if (lang_changed) bumpAuxiliaryUiVersion();
  if (lang_changed) {
    I18nCatalog::shared().configure(dsh_home_, config_.language);
    dock_state_.setEnglish(isEnglish());
    if (connectors_ctrl_) connectors_ctrl_->syncLanguage(isEnglish());
    rebuildWorkspaceGroups(known_workspaces_);
  }

  const bool proj_changed =
      lang_changed || config_.step_display_mode != prev.step_display_mode ||
      config_.step_collapse_timing != prev.step_collapse_timing ||
      config_.folded_replies != prev.folded_replies;
  const bool prompt_changed =
      config_.include_harness_identity != prev.include_harness_identity ||
      config_.include_runtime_context != prev.include_runtime_context;
  if (proj_changed || prompt_changed) {
    syncLiveProjectionPrefs();
  }
  if (proj_changed) {
    reloadActiveSessionProjectionAsync();
  }
  if (config_.agent_team_default_enabled != prev.agent_team_default_enabled && plugin_mgr_) {
    if (auto tsvc = plugin_mgr_->services().get<agent::TeamService>()) {
      tsvc->setDefaultEnabled(config_.agent_team_default_enabled);
    }
  }

  // 2. 模型提供商与默认模型/权限热更新（先注销已删除的自定义提供商）
  if (providers_) {
    for (const auto& old_p : prev.custom_providers) {
      const bool still_present = std::any_of(
          config_.custom_providers.begin(), config_.custom_providers.end(),
          [&](const compat::ModelRouteProfile& cur) { return cur.provider_id == old_p.provider_id; });
      if (!still_present) providers_->unregisterProvider(old_p.provider_id);
    }
    providers_->loadFromConfig(config_);
  }
  rebuildModelAndEffortOptions();

  if (config_.default_permission_mode != prev.default_permission_mode) {
    config_.default_permission_mode = agent::normalizePermissionPreset(config_.default_permission_mode);
    const auto parsed = agent::sandboxModeForPermissionPreset(config_.default_permission_mode);
    if (world_registry_) world_registry_->setDefaultSandboxMode(parsed);
    if (active_session_id_.empty() && !staged_permission_mode_.has_value()) {
      resolveActiveWorld();
    }
  }
  if (session_mgr_) {
    auto def = session_mgr_->defaultAgentOptions();
    def.selection.provider = config_.default_provider;
    def.selection.model = config_.default_model;
    def.selection.reasoning_effort = config_.default_reasoning_effort;
    def.permission_preset = config_.default_permission_mode;
    def.sandbox_mode = agent::sandboxModeForPermissionPreset(config_.default_permission_mode);
    def.approval_policy = agent::approvalPolicyForPermissionPreset(config_.default_permission_mode);
    def.ui_locale = config_.language;
    def.disable_progress_updates = config_.progress_updates_disabled;
    def.include_harness_identity = config_.include_harness_identity;
    def.include_runtime_context = config_.include_runtime_context;
    def.prompt_live_settings = prompt_live_settings_;
    session_mgr_->setDefaultAgentOptions(std::move(def));
  }

  // 3. 自定义 MCP 热重载已由 ConnectorsController::checkExternalPatchReload() 异步驱动；
  //    尚未绑定窗口控制器时直接同步通知 ConnectorsService 对账
  if (!connectors_ctrl_ && plugin_mgr_) {
    if (auto cs = plugin_mgr_->services().get<plugin::ConnectorsService>()) {
      if (auto snap = config_store_->loadMcpPatchSnapshot();
          snap && snap.value().revision != cs->cachedSnapshot().revision) {
        cs->onExternalPatchReloaded(snap.value());
      }
    }
  }

  // 4. 共享插件热同步：常驻基础插件同步开关与配置，实验性共享配置插件仅同步 config（保留本地启停开关），
  //    computer-use 同步启用意图与跨端共享偏好键（保留沙盒等本地独有键）
  if (plugin_mgr_) {
    bool shared_plugin_changed = false;
    auto syncEnabledIntent = [&](std::string_view pid) {
      const auto info = plugin_mgr_->getPluginInfo(pid);
      if (!info) return;
      const std::string key(pid);
      const auto prev_it = prev.plugins.find(key);
      const auto next_it = config_.plugins.find(key);
      const bool default_en = info->manifest.default_enabled;
      const bool prev_en = (prev_it != prev.plugins.end() && prev_it->second.enabled.has_value())
                               ? *prev_it->second.enabled
                               : default_en;
      const bool next_en = (next_it != config_.plugins.end() && next_it->second.enabled.has_value())
                               ? *next_it->second.enabled
                               : default_en;
      if (prev_en != next_en || info->enabled_intent != next_en) {
        (void)plugin_mgr_->setPluginEnabled(pid, next_en);
        shared_plugin_changed = true;
      }
    };
    auto syncPlugin = [&](std::string_view pid, bool sync_enabled) {
      if (sync_enabled) syncEnabledIntent(pid);
      const std::string key(pid);
      const auto prev_it = prev.plugins.find(key);
      const auto next_it = config_.plugins.find(key);
      const nlohmann::json prev_cfg =
          (prev_it != prev.plugins.end() && prev_it->second.config.is_object()) ? prev_it->second.config
                                                                                : nlohmann::json::object();
      const nlohmann::json next_cfg =
          (next_it != config_.plugins.end() && next_it->second.config.is_object()) ? next_it->second.config
                                                                                   : nlohmann::json::object();
      if (prev_cfg != next_cfg) {
        (void)plugin_mgr_->updatePluginConfig(pid, next_cfg);
        shared_plugin_changed = true;
      }
    };
    syncPlugin("subagent", true);
    syncPlugin("web-search", true);
    syncPlugin("cot-translation", false);
    syncPlugin("plugin-market", false);

    // 同步 computer-use：启用意图 + 跨端共享偏好键（缺失键置 null 以清除旧 user_config 并触发热更新）
    if (const auto cua_pre = plugin_mgr_->getPluginInfo("computer-use")) {
      const auto next_it = config_.plugins.find("computer-use");
      const bool next_en = (next_it != config_.plugins.end() && next_it->second.enabled.has_value())
                               ? *next_it->second.enabled
                               : cua_pre->manifest.default_enabled;
      // 外部同步停用 computer-use 前先关闭本地投屏窗，避免持有旧服务句柄泄漏窗口
      if (!next_en && cua_pip_) cua_pip_->closeWindow();
    }
    syncEnabledIntent("computer-use");
    if (const auto cua_info = plugin_mgr_->getPluginInfo("computer-use")) {
      const auto prev_it = prev.plugins.find("computer-use");
      const auto next_it = config_.plugins.find("computer-use");
      const nlohmann::json prev_cfg =
          (prev_it != prev.plugins.end() && prev_it->second.config.is_object()) ? prev_it->second.config
                                                                                : nlohmann::json::object();
      const nlohmann::json next_cfg =
          (next_it != config_.plugins.end() && next_it->second.config.is_object()) ? next_it->second.config
                                                                                   : nlohmann::json::object();
      nlohmann::json cua_patch = nlohmann::json::object();
      bool cua_cfg_changed = false;
      for (const char* k : {"block_system_input", "block_preview", "block_animations",
                            "approval_timeout_ms", "offer_skill", "progressive_disclosure",
                            "requireSystemInputApproval", "agentPreset",
                            "recentActivityWindowMs", "maxAppMatches", "timeoutMs", "maxElements", "maxDepth",
                            "maxClickHoldMs", "dragDurationMs", "dragSteps", "inputGap", "standaloneRunCode",
                            "max_elements", "max_depth"}) {
        const bool prev_has = prev_cfg.contains(k);
        const bool next_has = next_cfg.contains(k);
        const bool cur_has = cua_info->user_config.is_object() && cua_info->user_config.contains(k);
        cua_patch[k] = next_has ? next_cfg[k] : nlohmann::json(nullptr);
        if (prev_has != next_has || (prev_has && prev_cfg[k] != next_cfg[k]) ||
            cur_has != next_has || (cur_has && cua_info->user_config[k] != next_cfg[k])) {
          cua_cfg_changed = true;
        }
      }
      if (cua_cfg_changed) {
        (void)plugin_mgr_->updatePluginConfig("computer-use", std::move(cua_patch));
        shared_plugin_changed = true;
      }
    }

    if (shared_plugin_changed && ui_plugin_host_) {
      ui_plugin_host_->bindServiceNotifications();
    }
    if (!plugin_mgr_->isActive("computer-use")) {
      if (cua_pip_) cua_pip_->closeWindow();
    } else if (shared_plugin_changed) {
      syncCuaPipWindow();
    }
  }

  // 5. 同步刷新共享凭据缓存（用户可能已新增 API Key）
  if (account_ctrl_) account_ctrl_->invalidateCredentialCache();
  if (cred_store_) {
    auto self = shared_from_this();
    pool_.post([self]() {
      if (auto refs = self->cred_store_->listManagedRefs(); refs) {
        self->postUi([self, list = std::move(refs.value())]() mutable {
          self->managed_cred_refs_ = std::move(list);
        }, el::PostScope::Recompose);
      }
    });
  }

  if ((lang_changed || theme_pref_changed || config_.dark_theme != prev.dark_theme) && ui_plugin_host_) {
    ui_plugin_host_->notifyUiContextChanged();
  }
  notifyUiChanged();
}

}  // namespace dsh::ui
