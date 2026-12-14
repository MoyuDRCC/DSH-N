#include "plugin/plugin_manager.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "compat/zip_archive.h"
#include "plugin/services/ui_contribution_store.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <stop_token>
#include <utility>

namespace dsh::plugin {

namespace {

std::string trimAscii(std::string_view sv) {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
  return std::string(sv);
}

std::string toLowerAscii(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (unsigned char c : sv) out.push_back(static_cast<char>(std::tolower(c)));
  return out;
}

// 剥离包名前缀与 -bundle/-profile 后缀以统一匹配官方插件与官方连接器短标识
std::string normalizePluginSpecStem(std::string_view low) {
  std::string s(low);
  if (s.starts_with("@deepseek-ai/")) s.erase(0, std::string_view("@deepseek-ai/").size());
  if (s.starts_with("dsh-experimental-")) {
    s.erase(0, std::string_view("dsh-experimental-").size());
  } else if (s.starts_with("dsh-")) {
    s.erase(0, std::string_view("dsh-").size());
  }
  if (s.ends_with("-bundle")) {
    s.erase(s.size() - std::string_view("-bundle").size());
  } else if (s.ends_with("-profile")) {
    s.erase(s.size() - std::string_view("-profile").size());
  }
  return s;
}

bool isValidBundlePluginId(std::string_view pid) noexcept {
  if (pid.empty() || pid.size() > 128 || pid == "." || pid.find("..") != std::string_view::npos) {
    return false;
  }
  const auto first = static_cast<unsigned char>(pid.front());
  if (!std::isalnum(first)) return false;
  for (unsigned char c : pid) {
    if (!(std::isalnum(c) || c == '-' || c == '_' || c == '.')) return false;
  }
  return true;
}

bool equalsPluginJsonIgnoreCase(const std::filesystem::path& p) {
  std::wstring s = p.wstring();
  for (wchar_t& ch : s) {
    if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
  }
  return s == L"plugin.json";
}

struct StageCleanupGuard {
  std::filesystem::path path;
  ~StageCleanupGuard() {
    std::error_code e;
    if (!path.empty()) std::filesystem::remove_all(path, e);
  }
};

}  // namespace

std::string resolveOfficialPluginSpec(std::string_view spec, const PluginManager* mgr) {
  std::string s = trimAscii(spec);
  if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
    s = trimAscii(std::string_view(s).substr(1, s.size() - 2));
  }
  if (s.empty() || s.find('\\') != std::string::npos || s.find(':') != std::string::npos) return {};
  const size_t ver_at = s.find('@', 1);
  if (ver_at != std::string::npos) s.erase(ver_at);
  const std::string low = toLowerAscii(s);
  if (low.empty() || (low.find('/') != std::string::npos && !low.starts_with("@deepseek-ai/"))) return {};

  std::vector<PluginRuntimeInfo> all;
  if (mgr != nullptr) {
    all = mgr->listPlugins();
    for (const auto& p : all) {
      if (p.manifest.hidden_from_manager) continue;
      if (low == toLowerAscii(p.manifest.id) ||
          (!p.manifest.package_name.empty() && low == toLowerAscii(p.manifest.package_name))) {
        return p.manifest.id;
      }
    }
  }

  static constexpr std::pair<std::string_view, std::string_view> kStemAliases[] = {
      // 7 个官方应用连接器与实验插件 connectors
      {"connectors", "connectors"},
      {"ui-connectors", "connectors"},
      {"client-ui-connectors", "connectors"},
      {"feishu", "feishu"},
      {"wecom", "wecom"},
      {"dingtalk", "dingtalk"},
      {"tencent-meeting", "tencent-meeting"},
      {"notion", "notion"},
      {"tencent-docs", "tencent-docs"},
      {"linear", "linear"},
      // 既有全部官方内置与按需扩展插件别名
      {"auto-review", "auto-review"},
      {"timeline", "timeline"},
      {"worktree", "worktree"},
      {"tool-worktree", "worktree"},
      {"forge", "forge"},
      {"inspector", "session-inspector"},
      {"session-inspector", "session-inspector"},
      {"cot-translation", "cot-translation"},
      {"terminal", "terminal-tools"},
      {"terminal-tools", "terminal-tools"},
      {"session-search", "session-search"},
      {"session-titles", "session-titles"},
      {"sidechat", "sidechat"},
      {"ui-sidechat", "sidechat"},
      {"client-ui-sidechat", "sidechat"},
      {"ralph", "ralph"},
      {"badge-skill", "badge-skill"},
      {"deepseek-chat-import", "deepseek-chat-import"},
      {"chat-import", "deepseek-chat-import"},
      {"plugin-market", "plugin-market"},
      {"voice-input", "voice-input"},
      {"cua", "computer-use"},
      {"computer-use", "computer-use"},
      {"browser-use", "browser-use"},
      {"subagent-codex", "subagent-codex"},
      {"codex", "subagent-codex"},
      {"subagent-claude-code", "subagent-claude-code"},
      {"claude-code", "subagent-claude-code"},
      {"session-messaging", "session-messaging"},
      {"session-auto-resume", "session-auto-resume"},
      {"plugin-dev-tools", "plugin-dev-tools"},
  };

  const std::string stem = normalizePluginSpecStem(low);
  if (!stem.empty()) {
    for (const auto& [alias_stem, target_id] : kStemAliases) {
      if (stem == alias_stem) {
        if (mgr == nullptr || mgr->getPluginInfo(target_id).has_value()) {
          return std::string(target_id);
        }
      }
    }
    if (mgr != nullptr) {
      for (const auto& p : all) {
        if (p.manifest.hidden_from_manager || p.manifest.source != PluginSource::Builtin) continue;
        if (stem == normalizePluginSpecStem(toLowerAscii(p.manifest.id)) ||
            (!p.manifest.package_name.empty() &&
             stem == normalizePluginSpecStem(toLowerAscii(p.manifest.package_name)))) {
          return p.manifest.id;
        }
      }
    }
  }
  return {};
}

void PluginManager::setOfficialConnectorHandler(OfficialConnectorInstallFn install_fn,
                                                OfficialConnectorUninstallFn uninstall_fn) {
  std::scoped_lock lk(mu_);
  official_install_fn_ = std::move(install_fn);
  official_uninstall_fn_ = std::move(uninstall_fn);
}

Result<void> PluginManager::markOfficialConnectorInstalled(std::string_view id, bool installed) {
  std::string target_id(id);
  PluginState cur_state = PluginState::Disabled;
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(target_id);
    if (it == entries_.end()) {
      return Error::make(ErrorDomain::Internal, "PLUGIN_NOT_FOUND", "Unknown plugin: " + target_id);
    }
    it->second.installed = installed;
    it->second.has_installed_decision = true;
    if (!installed) {
      it->second.enabled_intent = false;
      it->second.last_error.clear();
    }
    cur_state = it->second.state;
  }
  if (!installed) {
    if (auto contrib = host_.service_registry ? host_.service_registry->get<UiContributionStore>() : nullptr) {
      contrib->clearColdCacheForPlugin(target_id);
    }
  }
  if (host_.bus) {
    host_.bus->publish(PluginStateChangedEvent{target_id, cur_state});
  }
  return Result<void>::success();
}

Result<void> PluginManager::installOfficialConnector(std::string_view id,
                                                     OfficialConnectorProgressCb progress_cb,
                                                     std::stop_token stop) {
  // 防同连接器并发重复安装互相覆盖或删除缓存目录，析构时自动释放占用标记
  struct InstallingGuard {
    PluginManager* mgr = nullptr;
    std::string id;
    ~InstallingGuard() {
      if (!mgr || id.empty()) return;
      std::scoped_lock lk(mgr->mu_);
      mgr->installing_official_ids_.erase(id);
    }
  } installing_guard{this, {}};

  std::string target_id(id);
  OfficialConnectorInstallFn install_fn;
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(target_id);
    if (it == entries_.end()) {
      const std::string resolved = resolveOfficialPluginSpec(id, this);
      if (!resolved.empty()) {
        target_id = resolved;
        it = entries_.find(target_id);
      }
    }
    if (it == entries_.end()) {
      return Error::make(ErrorDomain::Internal, "PLUGIN_NOT_FOUND", "Unknown plugin: " + std::string(id));
    }
    if (!it->second.manifest.official_connector) {
      return Error::make(ErrorDomain::Internal, "NOT_OFFICIAL_CONNECTOR",
                         "Plugin is not an official connector: " + target_id);
    }
    if (it->second.installed) {
      return Result<void>::success();
    }
    if (!installing_official_ids_.insert(target_id).second) {
      return Error::make(ErrorDomain::LockContention, "OFFICIAL_CONNECTOR_INSTALL_IN_PROGRESS",
                         "Official connector installation already in progress: " + target_id);
    }
    installing_guard.id = target_id;
    install_fn = official_install_fn_;
  }

  if (!install_fn) {
    return Error::make(ErrorDomain::Internal, "OFFICIAL_CONNECTOR_HANDLER_UNSET",
                       "Official connector install handler is not configured");
  }

  // 合并调用方取消令牌与全局连接器停机令牌，确保退出或用户取消均能立即中止下载
  std::stop_source combined_stop;
  std::stop_callback on_caller_stop(stop, [&combined_stop]() { combined_stop.request_stop(); });
  std::stop_callback on_host_stop(connector_io_stop_.get_token(),
                                  [&combined_stop]() { combined_stop.request_stop(); });
  if (combined_stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "INSTALL_CANCELLED", "Official connector installation cancelled");
  }

  // 在不持有 mu_ / lifecycle_mu_ 的状态下执行耗时网络下载与解压，避免阻塞插件查询与关机
  auto res = install_fn(target_id, progress_cb, combined_stop.get_token());
  if (!res) return res;
  if (combined_stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "INSTALL_CANCELLED", "Official connector installation cancelled");
  }
  return markOfficialConnectorInstalled(target_id, true);
}

Result<void> PluginManager::uninstallOfficialConnector(std::string_view id) {
  std::scoped_lock llk(lifecycle_mu_);
  std::string target_id(id);
  OfficialConnectorUninstallFn uninstall_fn;
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(target_id);
    if (it == entries_.end()) {
      const std::string resolved = resolveOfficialPluginSpec(id, this);
      if (!resolved.empty()) {
        target_id = resolved;
        it = entries_.find(target_id);
      }
    }
    if (it == entries_.end()) {
      return Error::make(ErrorDomain::Internal, "PLUGIN_NOT_FOUND", "Unknown plugin: " + std::string(id));
    }
    if (!it->second.manifest.official_connector) {
      return Error::make(ErrorDomain::Internal, "NOT_OFFICIAL_CONNECTOR",
                         "Plugin is not an official connector: " + target_id);
    }
    if (installing_official_ids_.contains(target_id)) {
      return Error::make(ErrorDomain::LockContention, "OFFICIAL_CONNECTOR_INSTALL_IN_PROGRESS",
                         "Official connector installation is in progress: " + target_id);
    }
    uninstall_fn = official_uninstall_fn_;
  }

  // 先停用连接器与下游依赖，释放运行态句柄和 Windows 二进制映像占用
  (void)setPluginEnabled(target_id, false);
  if (uninstall_fn) {
    if (auto r = uninstall_fn(target_id); !r) {
      return r;
    }
  }
  return markOfficialConnectorInstalled(target_id, false);
}

size_t PluginManager::discoverBundles(const std::filesystem::path& plugins_root) {
  const std::filesystem::path root = plugins_root.empty() ? (host_.dsh_home / "plugins") : plugins_root;
  std::error_code ec;
  if (!std::filesystem::exists(root, ec) || !std::filesystem::is_directory(root, ec)) {
    return 0;
  }

  size_t loaded_count = 0;
  std::scoped_lock lk(mu_);
  for (const auto& dir_entry : std::filesystem::directory_iterator(root, ec)) {
    if (!dir_entry.is_directory(ec)) continue;
    auto parsed = loadBundleFromDirectory(dir_entry.path());
    if (!parsed) continue;

    const std::string id = parsed.value().manifest.id;
    auto it = entries_.find(id);
    if (it != entries_.end() && it->second.manifest.source == PluginSource::Builtin) {
      // 禁止外部目录包覆盖同名内置插件
      continue;
    }

    const bool existed = (it != entries_.end());
    ManagedEntry& e = entries_[id];
    e.installed = true;
    if (!existed) {
      e.enabled_intent = parsed.value().manifest.default_enabled;
      registration_order_.push_back(id);
    }
    e.manifest = std::move(parsed.value().manifest);
    e.bundle_dir = std::move(parsed.value().bundle_dir);
    e.factory = std::move(parsed.value().factory);
    e.effective_config = resolveEffectiveConfig(e.manifest, e.user_config);
    ++loaded_count;
  }
  return loaded_count;
}

Result<std::string> PluginManager::installBundleSpec(
    const nlohmann::json& manifest_json,
    const std::unordered_map<std::string, std::string>& extra_files,
    bool enable_immediately) {
  if (!manifest_json.is_object() || !manifest_json.contains("id") || !manifest_json["id"].is_string()) {
    return Error::make(ErrorDomain::Format, "INVALID_MANIFEST", "Bundle manifest requires string id");
  }
  const std::string id = manifest_json["id"].get<std::string>();
  if (!isValidBundlePluginId(id)) {
    return Error::make(ErrorDomain::Format, "INVALID_PLUGIN_ID", "Unsafe plugin id: " + id);
  }

  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(id);
    if (it != entries_.end() && it->second.manifest.source == PluginSource::Builtin) {
      return Error::make(ErrorDomain::Internal, "BUILTIN_CONFLICT", "Cannot overwrite builtin plugin: " + id);
    }
  }

  const std::filesystem::path dir = host_.dsh_home / "plugins" / utf::utf8ToWide(id);
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);

  for (const auto& [rel_path, content] : extra_files) {
    if (rel_path.find(':') != std::string::npos) continue;
    const std::filesystem::path rel = std::filesystem::path(utf::utf8ToWide(rel_path)).lexically_normal();
    if (rel.empty() || rel.is_absolute() || rel.has_root_name() || rel.has_root_directory() ||
        rel == L"." || equalsPluginJsonIgnoreCase(rel)) {
      continue;
    }
    bool unsafe_seg = false;
    for (const auto& seg : rel) {
      if (seg == L".." || seg == L".") {
        unsafe_seg = true;
        break;
      }
    }
    if (unsafe_seg) continue;
    const auto target = dir / rel;
    std::filesystem::create_directories(target.parent_path(), ec);
    std::ofstream fout(target, std::ios::binary | std::ios::trunc);
    if (fout.is_open()) {
      fout.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
  }

  {
    std::ofstream out(dir / "plugin.json", std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
      return Error::make(ErrorDomain::Io, "WRITE_FAILED", "Cannot write plugin.json");
    }
    const std::string dumped = manifest_json.dump(2) + "\n";
    out.write(dumped.data(), static_cast<std::streamsize>(dumped.size()));
  }

  auto parsed = loadBundleFromDirectory(dir);
  if (!parsed) return parsed.error();

  std::scoped_lock llk(lifecycle_mu_);
  deactivateOneById(id, PluginState::Disabled);
  {
    std::scoped_lock lk(mu_);
    const bool existed = entries_.contains(id);
    auto& e = entries_[id];
    e.installed = true;
    e.manifest = std::move(parsed.value().manifest);
    e.bundle_dir = dir;
    e.factory = std::move(parsed.value().factory);
    e.effective_config = resolveEffectiveConfig(e.manifest, e.user_config);
    if (!existed) {
      registration_order_.push_back(id);
    }
  }
  if (enable_immediately) {
    auto r = setPluginEnabled(id, true);
    if (!r) return r.error();
  }
  return id;
}

Result<PackagePreviewInfo> PluginManager::inspectPackageFile(const std::filesystem::path& pkg_path) const {
  auto preview = inspectDshnPackage(pkg_path);
  if (!preview) return preview.error();
  std::scoped_lock lk(mu_);
  if (auto it = entries_.find(preview.value().manifest.id); it != entries_.end()) {
    preview.value().already_installed = true;
    preview.value().installed_version = it->second.manifest.version;
  }
  return preview;
}

Result<std::string> PluginManager::installPackageFile(const std::filesystem::path& pkg_path,
                                                      bool enable_immediately) {
  auto preview = inspectPackageFile(pkg_path);
  if (!preview) return preview.error();
  if (!preview.value().platform_supported) {
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED_PLATFORM",
                       "Package does not contain native binary for " + preview.value().current_platform);
  }
  const std::string id = preview.value().manifest.id;
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(id);
    if (it != entries_.end() && it->second.manifest.source == PluginSource::Builtin) {
      return Error::make(ErrorDomain::Internal, "BUILTIN_CONFLICT", "Cannot overwrite builtin plugin: " + id);
    }
  }

  // 解压至同磁盘临时目录并校验清单合法性，确保失败不破坏旧插件
  const std::filesystem::path plugins_root = host_.dsh_home / "plugins";
  const std::filesystem::path stage_dir = plugins_root / (".stage-" + id + "-" + crypto::randomUuidV4().substr(0, 8));
  StageCleanupGuard stage_guard{stage_dir};

  auto ext = compat::extractZipToDirectory(pkg_path, stage_dir);
  if (!ext) return ext.error();
  auto verified = loadBundleFromDirectory(stage_dir);
  if (!verified) return verified.error();
  if (verified.value().manifest.id != id) {
    return Error::make(ErrorDomain::Format, "MANIFEST_ID_MISMATCH", "Extracted plugin.json id mismatch");
  }

  std::scoped_lock llk(lifecycle_mu_);
  return installBundleFromDirectory(stage_dir, enable_immediately);
}

Result<std::string> PluginManager::installBundleFromDirectory(const std::filesystem::path& src_dir,
                                                              bool enable_immediately) {
  auto verified = loadBundleFromDirectory(src_dir);
  if (!verified) return verified.error();
  const std::string id = verified.value().manifest.id;
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(id);
    if (it != entries_.end() && it->second.manifest.source == PluginSource::Builtin) {
      return Error::make(ErrorDomain::Internal, "BUILTIN_CONFLICT", "Cannot overwrite builtin plugin: " + id);
    }
  }

  std::scoped_lock llk(lifecycle_mu_);
  // 覆盖更新前先停用旧实例，释放 Windows 原生 .exe 映像锁与 WebView 句柄
  deactivateOneById(id, PluginState::Disabled);

  const std::filesystem::path plugins_root = host_.dsh_home / "plugins";
  const std::filesystem::path dst_dir = plugins_root / utf::utf8ToWide(id);
  std::error_code ec;
  const auto src_canon = std::filesystem::weakly_canonical(src_dir, ec);
  ec.clear();
  const auto dst_canon = std::filesystem::weakly_canonical(dst_dir, ec);
  ec.clear();
  if (src_canon != dst_canon) {
    const std::filesystem::path stage_dir =
        plugins_root / (".stage-" + id + "-" + crypto::randomUuidV4().substr(0, 8));
    StageCleanupGuard stage_guard{stage_dir};

    std::filesystem::create_directories(stage_dir.parent_path(), ec);
    ec.clear();
    std::filesystem::copy(src_dir, stage_dir,
                          std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing,
                          ec);
    if (ec) return Error::make(ErrorDomain::Io, "COPY_BUNDLE_FAILED", ec.message());
    std::filesystem::remove_all(dst_dir, ec);
    ec.clear();
    std::filesystem::rename(stage_dir, dst_dir, ec);
    if (ec) {
      ec.clear();
      std::filesystem::create_directories(dst_dir.parent_path(), ec);
      std::filesystem::copy(stage_dir, dst_dir,
                            std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing,
                            ec);
      if (ec) return Error::make(ErrorDomain::Io, "INSTALL_DIRECTORY_FAILED", ec.message());
    } else {
      stage_guard.path.clear();
    }
  }

  auto parsed = loadBundleFromDirectory(dst_dir);
  if (!parsed) return parsed.error();
  {
    std::scoped_lock lk(mu_);
    const bool existed = entries_.contains(id);
    auto& e = entries_[id];
    e.installed = true;
    e.manifest = std::move(parsed.value().manifest);
    e.bundle_dir = dst_dir;
    e.factory = std::move(parsed.value().factory);
    e.effective_config = resolveEffectiveConfig(e.manifest, e.user_config);
    if (!existed) registration_order_.push_back(id);
  }
  if (enable_immediately) {
    auto r = setPluginEnabled(id, true);
    if (!r) return r.error();
  }
  return id;
}

Result<void> PluginManager::uninstallBundle(std::string_view id, bool purge_data) {
  std::scoped_lock llk(lifecycle_mu_);
  std::filesystem::path dir_to_remove;
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(std::string(id));
    if (it == entries_.end()) {
      return Error::make(ErrorDomain::Internal, "PLUGIN_NOT_FOUND", "Unknown plugin: " + std::string(id));
    }
    if (it->second.manifest.source != PluginSource::Bundle) {
      return Error::make(ErrorDomain::Sandbox, "CANNOT_UNINSTALL_BUILTIN",
                         "Built-in plugins cannot be uninstalled");
    }
  }
  (void)setPluginEnabled(id, false);
  {
    std::scoped_lock lk(mu_);
    if (auto it = entries_.find(std::string(id)); it != entries_.end()) {
      dir_to_remove = it->second.bundle_dir;
      entries_.erase(it);
    }
    registration_order_.erase(
        std::remove(registration_order_.begin(), registration_order_.end(), std::string(id)),
        registration_order_.end());
  }

  std::error_code ec;
  if (!dir_to_remove.empty()) {
    std::filesystem::remove_all(dir_to_remove, ec);
  }
  if (purge_data) {
    // 仅清理 DSH-N 专属隔离插件数据目录，严禁触碰原版 DSH 的 $DSH_HOME/plugin-data/<id>
    std::filesystem::remove_all(compat::nativeDataDir(host_.dsh_home) / "plugin-data" / utf::utf8ToWide(id), ec);
  }
  return Result<void>::success();
}

}  // namespace dsh::plugin
