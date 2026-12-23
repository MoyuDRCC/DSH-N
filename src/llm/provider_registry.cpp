#include "llm/provider_internal.h"
#include "llm/protocol_wire.h"
#include "llm/provider_catalog.h"
#include "llm/provider_login.h"
#include "llm/extended_protocols.h"

#include "account/client_identity.h"
#include "base/crypto.h"
#include "base/log.h"
#include "llm/deepseek/image_normalizer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdint>
#include <ctime>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "base/utf.h"

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <cerrno>
#  include <csignal>
#  include <poll.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace dsh::llm {

namespace {

compat::ModelDefinition makeModel(std::string id, std::string name = {},
                                  int64_t ctx = 1'048'576, int max_tok = 256'000,
                                  std::vector<std::string> modalities = {"text"}) {
  compat::ModelDefinition m;
  m.id = std::move(id);
  m.name = name.empty() ? m.id : std::move(name);
  m.context_window = ctx;
  m.max_tokens = max_tok;
  m.input_modalities = std::move(modalities);
  return m;
}

std::vector<compat::ModelDefinition> defaultDeepSeekModels() {
  auto flash = makeModel("deepseek-flash", "DeepSeek-V4.1-Flash", 1'048'576, 256'000, {"text", "image"});
  flash.system_prompt_update = "in-history";
  flash.tool_update = "addition-only";
  auto pro = makeModel("deepseek-v4-pro", "DeepSeek-V4-Pro", 1'048'576, 256'000, {"text"});
  applyBuiltinDeepSeekReasoningEfforts(flash);
  applyBuiltinDeepSeekReasoningEfforts(pro);
  return {std::move(flash), std::move(pro)};
}

}  // namespace

struct ProviderRegistry::CatalogBridge {
  std::mutex mu;
  ProviderRegistry* owner = nullptr;
};

ProviderRegistry::ProviderRegistry(std::shared_ptr<net::IHttpTransport> transport,
                                   std::shared_ptr<compat::CredentialStore> credentials,
                                   std::shared_ptr<account::DeepSeekAccountService> account,
                                   std::shared_ptr<compat::AttachmentStore> attachments,
                                   std::filesystem::path dsh_home)
    : catalog_bridge_(std::make_shared<CatalogBridge>()),
      transport_(std::move(transport)),
      credentials_(std::move(credentials)),
      account_(std::move(account)),
      attachments_(std::move(attachments)),
      dsh_home_(std::move(dsh_home)) {
  catalog_bridge_->owner = this;
  if (!account_ && transport_ && credentials_) {
    account_ = std::make_shared<account::DeepSeekAccountService>(transport_, credentials_);
  }
  if (!dsh_home_.empty() && transport_) {
    files_service_ = std::make_shared<DsFilesService>(dsh_home_, transport_);
    models_catalog_ = std::make_shared<DsModelsCatalog>(dsh_home_, transport_);
  }

  auto ds_models = defaultDeepSeekModels();
  if (models_catalog_) {
    if (auto cached = models_catalog_->loadCached("https://api.deepseek.com/anthropic")) {
      ds_models = std::move(*cached);
    }
  }
  auto bridge = catalog_bridge_;
  auto on_catalog = [bridge](const std::vector<compat::ModelDefinition>& models) {
    std::scoped_lock lk(bridge->mu);
    if (bridge->owner) bridge->owner->updateDeepSeekCatalogModels(models);
  };

  // 账号优先计费路由（未登录时自动回退 DEEPSEEK_API_KEY）
  compat::ModelRouteProfile ds_acc;
  ds_acc.provider_id = "deepseek-account";
  ds_acc.display_name = "DeepSeek Account";
  ds_acc.protocol = "deepseek-messages";
  ds_acc.base_url = "https://api.deepseek.com/anthropic";
  ds_acc.api_key_env = "DEEPSEEK_API_KEY";
  ds_acc.thinking_format = "deepseek";
  ds_acc.models = ds_models;
  registerProvider(detail::createHttpLlmProvider(
      ds_acc, transport_, credentials_, account_, detail::DeepSeekAuthOrder::PreferAccountThenApiKey, RetryPolicy{},
      attachments_, dsh_home_, files_service_, models_catalog_, on_catalog));

  // 官方默认走 Anthropic Messages 兼容协议（https://api.deepseek.com/anthropic）
  compat::ModelRouteProfile ds;
  ds.provider_id = "deepseek-official";
  ds.display_name = "DeepSeek";
  ds.protocol = "deepseek-messages";
  ds.base_url = "https://api.deepseek.com/anthropic";
  ds.api_key_env = "DEEPSEEK_API_KEY";
  ds.thinking_format = "deepseek";
  ds.models = std::move(ds_models);
  registerProvider(detail::createHttpLlmProvider(
      ds, transport_, credentials_, account_, detail::DeepSeekAuthOrder::PreferApiKeyThenAccount, RetryPolicy{},
      attachments_, dsh_home_, files_service_, models_catalog_, on_catalog));
}

ProviderRegistry::~ProviderRegistry() {
  if (catalog_bridge_) {
    std::scoped_lock lk(catalog_bridge_->mu);
    catalog_bridge_->owner = nullptr;
  }
}

bool ProviderRegistry::hasAttachmentStore() const noexcept {
  std::shared_lock lk(mu_);
  return attachments_ != nullptr;
}

void ProviderRegistry::setAttachmentContext(std::shared_ptr<compat::AttachmentStore> attachments,
                                            std::filesystem::path dsh_home) {
  std::shared_ptr<DsModelsCatalog> cat_copy;
  {
    std::unique_lock lk(mu_);
    attachments_ = std::move(attachments);
    dsh_home_ = std::move(dsh_home);
    if (!dsh_home_.empty() && transport_) {
      files_service_ = std::make_shared<DsFilesService>(dsh_home_, transport_);
      models_catalog_ = std::make_shared<DsModelsCatalog>(dsh_home_, transport_);
    }
    cat_copy = models_catalog_;
    for (auto& [pid, prov] : providers_) {
      const bool is_ds = (pid == "deepseek-account" || pid == "deepseek-official");
      detail::applyHttpProviderAttachmentContext(
          prov.get(), attachments_, dsh_home_, is_ds ? files_service_ : nullptr, is_ds ? models_catalog_ : nullptr);
    }
  }
  if (cat_copy && !deepseek_models_overridden_.load(std::memory_order_acquire)) {
    if (auto cached = cat_copy->loadCached("https://api.deepseek.com/anthropic")) {
      updateDeepSeekCatalogModels(*cached);
    }
  }
}

void ProviderRegistry::setOnCatalogUpdated(std::function<void()> cb) {
  std::unique_lock lk(mu_);
  on_catalog_updated_ = std::move(cb);
}

void ProviderRegistry::updateDeepSeekCatalogModels(const std::vector<compat::ModelDefinition>& models) {
  if (models.empty()) return;
  std::function<void()> notify_cb;
  {
    std::shared_lock lk(mu_);
    if (deepseek_models_overridden_.load(std::memory_order_acquire)) return;
    for (std::string_view pid : {"deepseek-account", "deepseek-official"}) {
      auto it = providers_.find(std::string(pid));
      if (it != providers_.end()) {
        detail::applyHttpProviderModels(it->second.get(), models);
      }
    }
    notify_cb = on_catalog_updated_;
  }
  if (notify_cb) notify_cb();
}

void ProviderRegistry::registerProvider(std::shared_ptr<ILlmProvider> provider, bool prioritize) {
  if (!provider) return;
  const std::string id = provider->info().id;
  std::unique_lock lk(mu_);
  providers_[id] = std::move(provider);
  auto it = std::find(provider_order_.begin(), provider_order_.end(), id);
  if (it != provider_order_.end()) provider_order_.erase(it);
  if (prioritize) {
    provider_order_.insert(provider_order_.begin(), id);
  } else {
    provider_order_.push_back(id);
  }
}

void ProviderRegistry::unregisterProvider(std::string_view provider_id) {
  std::unique_lock lk(mu_);
  const std::string key(provider_id);
  providers_.erase(key);
  provider_diagnostics_.erase(key);
  provider_order_.erase(std::remove(provider_order_.begin(), provider_order_.end(), key),
                        provider_order_.end());
}

void ProviderRegistry::loadFromConfig(const compat::NativeUiConfig& cfg) {
  const std::string ds_url =
      cfg.deepseek_base_url.empty() ? "https://api.deepseek.com/anthropic" : cfg.deepseek_base_url;
  // 目录模型列表为空数组等同省略继承；兼容层会把显式 [] 标成 overridden，这里归一为 effective 语义。
  const bool deepseek_models_explicit = cfg.deepseek_models_overridden && !cfg.deepseek_models.empty();
  deepseek_models_overridden_.store(deepseek_models_explicit, std::memory_order_release);
  std::shared_ptr<compat::AttachmentStore> cur_att;
  std::filesystem::path cur_home;
  std::shared_ptr<DsFilesService> cur_files;
  std::shared_ptr<DsModelsCatalog> cur_cat;
  {
    std::shared_lock lk(mu_);
    cur_att = attachments_;
    cur_home = dsh_home_;
    cur_files = files_service_;
    cur_cat = models_catalog_;
  }
  auto ds_models = deepseek_models_explicit ? cfg.deepseek_models : defaultDeepSeekModels();
  if (!deepseek_models_explicit && cur_cat) {
    if (auto cached = cur_cat->loadCached(ds_url)) {
      ds_models = std::move(*cached);
    }
  }
  const auto ds_retry = RetryPolicy::fromConfig(cfg.deepseek_retry_policy);
  auto bridge = catalog_bridge_;
  auto on_catalog = [bridge](const std::vector<compat::ModelDefinition>& models) {
    std::scoped_lock lk(bridge->mu);
    if (bridge->owner) bridge->owner->updateDeepSeekCatalogModels(models);
  };
  std::unordered_map<std::string, std::vector<std::string>> new_diagnostics;

  {
    compat::ModelRouteProfile ds_acc;
    ds_acc.provider_id = "deepseek-account";
    ds_acc.display_name = "DeepSeek Account";
    ds_acc.protocol = "deepseek-messages";
    ds_acc.base_url = ds_url;
    ds_acc.api_key_env = "DEEPSEEK_API_KEY";
    ds_acc.thinking_format = "deepseek";
    ds_acc.models_overridden = deepseek_models_explicit;
    ds_acc.models = ds_models;
    registerProvider(detail::createHttpLlmProvider(
        ds_acc, transport_, credentials_, account_, detail::DeepSeekAuthOrder::PreferAccountThenApiKey, ds_retry,
        cur_att, cur_home, cur_files, cur_cat, on_catalog));
  }

  {
    compat::ModelRouteProfile ds;
    ds.provider_id = "deepseek-official";
    ds.display_name = "DeepSeek";
    ds.protocol = "deepseek-messages";
    ds.base_url = ds_url;
    ds.api_key_env = "DEEPSEEK_API_KEY";
    ds.thinking_format = "deepseek";
    ds.models_overridden = deepseek_models_explicit;
    ds.models = ds_models;
    registerProvider(detail::createHttpLlmProvider(
        ds, transport_, credentials_, account_, detail::DeepSeekAuthOrder::PreferApiKeyThenAccount, ds_retry,
        cur_att, cur_home, cur_files, cur_cat, on_catalog));
  }

  for (auto it = cfg.custom_providers.rbegin(); it != cfg.custom_providers.rend(); ++it) {
    compat::ModelRouteProfile prof = *it;
    const CatalogProviderSpec* spec = findBuiltinProviderSpec(prof.provider_id);
    if (spec != nullptr) {
      prof.is_catalog = true;
      // 目录路由：凭据引用未写时用该提供商的首选环境变量；未写 models 时展开已安装目录的模型与能力。
      if (prof.api_key_env.empty() && !spec->credential_envs.empty()) prof.api_key_env = spec->credential_envs.front();
      if (prof.display_name.empty()) prof.display_name = spec->display_name;
      // 目录路由 models: [] 等同省略并继承目录；兼容层会把显式空数组标成 models_overridden，这里归一。
      if (prof.models.empty()) prof.models_overridden = false;
      if (prof.models.empty() && !prof.models_overridden) {
        prof.models.reserve(spec->models.size());
        for (const auto& cm : spec->models) prof.models.push_back(builtinModelToDefinition(cm));
      }
      // 目录里本构建未实现协议的模型不得进入可选列表（bedrock/vertex/mistral/interactions/codex/radius 等）。
      // 路由显式声明 api 时全路由共用该协议（按覆盖协议判定）；否则逐模型按目录协议过滤。
      if (prof.api_explicit && !prof.protocol.empty()) {
        if (!isSupportedCatalogProtocol(prof.protocol)) prof.models.clear();
      } else {
        std::erase_if(prof.models, [&](const compat::ModelDefinition& def) {
          const CatalogModelSpec* cm = findBuiltinModelSpec(*spec, def.id);
          if (cm == nullptr) return false;
          const std::string& protocol = !cm->protocol.empty() ? cm->protocol : prof.protocol;
          return !isSupportedCatalogProtocol(protocol);
        });
      }
      // modelOverrides：仅对目录路由且未显式替换 models 列表时生效（拒绝 models 与 modelOverrides 并存）。
      std::vector<std::string> provider_diags;
      if (!prof.model_overrides.empty() && prof.models_overridden) {
        provider_diags.push_back("llm-pi-ai: provider \"" + prof.provider_id +
                                 "\" sets modelOverrides beside a models list; models already replaces the "
                                 "served catalog, so declare the fields on its entries");
      } else if (!prof.model_overrides.empty()) {
        for (const auto& [model_id, ov] : prof.model_overrides) {
          std::string error = modelOverrideCatalogError(*spec, model_id);
          if (!error.empty()) {
            // 已保存的覆盖在目录升级后可保留并给出诊断，但不作用于路由；同名 ID 也不会被自动新增。
            provider_diags.push_back(error);
            DSH_LOG_WARN("llm", error);
            continue;
          }
          for (auto& def : prof.models) {
            if (def.id != model_id) continue;
            if (!ov.name.empty()) def.name = ov.name;
            if (ov.context_window > 0) def.context_window = ov.context_window;
            if (ov.max_tokens > 0) def.max_tokens = ov.max_tokens;
            if (!ov.input_modalities.empty()) def.input_modalities = ov.input_modalities;
            if (ov.disable_reasoning) {
              def.reasoning_efforts_specified = true;
              def.has_reasoning_efforts = false;
              def.reasoning_efforts.clear();
            } else if (ov.reasoning_efforts_specified) {
              def.reasoning_efforts_specified = true;
              def.has_reasoning_efforts = !ov.reasoning_efforts.empty();
              def.reasoning_efforts = ov.reasoning_efforts;
            }
            break;
          }
        }
      }
      if (!provider_diags.empty()) new_diagnostics[prof.provider_id] = std::move(provider_diags);
    }
    registerProvider(detail::createHttpLlmProvider(
                         prof, transport_, credentials_, nullptr, detail::DeepSeekAuthOrder::ApiKeyOnly,
                         RetryPolicy::fromConfig(prof.retry_policy), cur_att, cur_home),
                     /*prioritize=*/true);
  }
  {
    std::unique_lock lk(mu_);
    provider_diagnostics_ = std::move(new_diagnostics);
  }
}

std::shared_ptr<ILlmProvider> ProviderRegistry::find(std::string_view provider_id) const {
  std::shared_lock lk(mu_);
  auto it = providers_.find(std::string(provider_id));
  return it == providers_.end() ? nullptr : it->second;
}

std::vector<ProviderInfo> ProviderRegistry::listProviders() const {
  std::shared_lock lk(mu_);
  std::vector<ProviderInfo> out;
  out.reserve(provider_order_.size());
  for (const auto& id : provider_order_) {
    auto it = providers_.find(id);
    if (it != providers_.end()) {
      ProviderInfo info = it->second->info();
      if (auto diag_it = provider_diagnostics_.find(id); diag_it != provider_diagnostics_.end()) {
        info.diagnostics = diag_it->second;
      }
      out.push_back(std::move(info));
    }
  }
  return out;
}

std::optional<compat::ModelDefinition> ProviderRegistry::findModelDefinition(
    std::string_view provider_id, std::string_view model_id) const {
  auto prov = find(provider_id);
  if (!prov) return std::nullopt;
  const auto pi = prov->info();
  for (const auto& m : pi.models) {
    if (m.id == model_id) return m;
  }
  return std::nullopt;
}

bool ProviderRegistry::providerHasCredentials(std::string_view provider_id) const {
  // 账号路由只用账号授权令牌；官方 API 路由只用 DEEPSEEK_API_KEY，两者不可互相兜底判定自动候选可用。
  if (provider_id == "deepseek-account") {
    if (!account_) return false;
    auto tok = account_->resolveAccountToken();
    return tok && tok.value().has_value() && !tok.value()->empty();
  }
  if (provider_id == "deepseek-official") {
    if (!credentials_) return false;
    auto key = credentials_->resolve("DEEPSEEK_API_KEY");
    return key && key.value().has_value() && !key.value()->secret.empty();
  }
  return true;
}

bool ProviderRegistry::routeUsesAccountBilling(std::string_view provider_id) const {
  if (!account_) return false;
  auto tok = account_->resolveAccountToken();
  if (!tok || !tok.value().has_value() || tok.value()->empty()) return false;
  if (provider_id == "deepseek-account") return true;
  if (provider_id == "deepseek-official") {
    if (!credentials_) return true;
    auto key = credentials_->resolve("DEEPSEEK_API_KEY");
    return !key || !key.value().has_value() || key.value()->secret.empty();
  }
  return false;
}

}  // namespace dsh::llm
