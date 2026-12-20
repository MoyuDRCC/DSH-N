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

// 插件历史目录：$DSH_HOME/dsh-native/plugin-history/<id>/{last-good,pending}
// 放在插件扫描根之外，discoverBundles 不会误把历史版本当成已安装插件
std::filesystem::path pluginHistoryRoot(const std::filesystem::path& dsh_home) {
  return compat::nativeDataDir(dsh_home) / "plugin-history";
}

bool copyDirectoryRecursive(const std::filesystem::path& src, const std::filesystem::path& dst,
                            std::error_code& ec) {
  std::filesystem::create_directories(compat::toNativeLongPath(dst.parent_path()), ec);
  if (ec) return false;
  std::filesystem::copy(compat::toNativeLongPath(src), compat::toNativeLongPath(dst),
                        std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing, ec);
  return !ec;
}

// 读取 history/<id>/last-good 的插件版本；id 不匹配或与当前版本相同则不提供回滚
std::string readLastGoodVersion(const std::filesystem::path& dsh_home, const std::string& id,
                                const std::string& current_version) {
  const auto manifest = pluginHistoryRoot(dsh_home) / utf::utf8ToWide(id) / L"last-good" / L"plugin.json";
  std::ifstream in(compat::toNativeLongPath(manifest), std::ios::binary);
  if (!in.is_open()) return {};
  try {
    const nlohmann::json j = nlohmann::json::parse(in);
    if (j.value("id", std::string{}) != id) return {};
    const std::string version = j.value("version", std::string{});
    if (version.empty() || version == current_version) return {};
    return version;
  } catch (const std::exception&) {
    return {};
  }
}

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
      {"plugin-market", "plugin-market"},
      {"voice-input", "voice-input"},
      {"cua", "computer-use"},
      {"computer-use", "computer-use"},
      {"subagent-codex", "subagent-codex"},
      {"codex", "subagent-codex"},
      {"subagent-claude-code", "subagent-claude-code"},
      {"claude-code", "subagent-claude-code"},
      {"session-messaging", "session-messaging"},
      {"session-auto-resume", "session-auto-resume"},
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

  // 豁免文件只在锁外读一次；插件目录的文件解析沿用现有扫描顺序（mu_ 保护 entries_）
  const auto exemptions = readVersionExemptions(host_.dsh_home).exemptions;
  size_t loaded_count = 0;
  std::scoped_lock lk(mu_);
  for (const auto& dir_entry : std::filesystem::directory_iterator(root, ec)) {
    if (!dir_entry.is_directory(ec)) continue;
    // 跳过点目录：安装/更新的 .stage-* 暂存目录在扫描根内，崩溃残留不得被当作已安装插件
    const auto name = dir_entry.path().filename().native();
    if (!name.empty() && name[0] == L'.') continue;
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
    const std::string version = parsed.value().manifest.version;
    // 宿主版本要求从原始 plugin.json 读取（bundle 解析器不感知 engines/peerDependencies）
    e.host_requirement = readPluginHostRequirementFromDir(dir_entry.path());
    e.host_compat = evaluatePluginHostCompatibility(id, version, e.host_requirement, exemptions);
    e.last_good_version = readLastGoodVersion(host_.dsh_home, id, version);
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

  // 先在独立暂存目录落盘并校验：.dshn、目录包与内联清单共用同一套 preflight、快照与失败回滚
  const std::filesystem::path plugins_root = host_.dsh_home / "plugins";
  const std::filesystem::path stage_dir = plugins_root / (".stage-" + id + "-" + crypto::randomUuidV4().substr(0, 8));
  StageCleanupGuard stage_guard{stage_dir};
  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(stage_dir), ec);
  if (ec) return Error::make(ErrorDomain::Io, "WRITE_FAILED", ec.message());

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
    const auto target = stage_dir / rel;
    std::filesystem::create_directories(compat::toNativeLongPath(target.parent_path()), ec);
    std::ofstream fout(compat::toNativeLongPath(target), std::ios::binary | std::ios::trunc);
    if (fout.is_open()) {
      fout.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
  }

  {
    std::ofstream out(compat::toNativeLongPath(stage_dir / "plugin.json"), std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
      return Error::make(ErrorDomain::Io, "WRITE_FAILED", "Cannot write plugin.json");
    }
    const std::string dumped = manifest_json.dump(2) + "\n";
    out.write(dumped.data(), static_cast<std::streamsize>(dumped.size()));
  }

  auto parsed = loadBundleFromDirectory(stage_dir);
  if (!parsed) return parsed.error();
  return installBundleFromDirectory(stage_dir, enable_immediately);
}

Result<PackagePreviewInfo> PluginManager::inspectPackageFile(const std::filesystem::path& pkg_path) const {
  auto preview = inspectDshnPackage(pkg_path);
  if (!preview) return preview.error();
  {
    std::scoped_lock lk(mu_);
    if (auto it = entries_.find(preview.value().manifest.id); it != entries_.end()) {
      preview.value().already_installed = true;
      preview.value().installed_version = it->second.manifest.version;
    }
  }
  const auto& manifest = preview.value().manifest;
  preview.value().host_compatibility = evaluateHostCompatibility(
      manifest.id, manifest.version, readPluginHostRequirementFromPackage(pkg_path));
  preview.value().runtime_diagnostic = unsupportedRuntimeDiagnostic(manifest.runtime.type);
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
  if (!preview.value().runtime_diagnostic.empty()) {
    return Error::make(ErrorDomain::Format, "UNSUPPORTED_RUNTIME", preview.value().runtime_diagnostic);
  }
  if (!preview.value().host_compatibility.compatible) {
    return Error::make(ErrorDomain::Internal, "HOST_INCOMPATIBLE", preview.value().host_compatibility.warning);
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
  const std::string version = verified.value().manifest.version;
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(id);
    if (it != entries_.end() && it->second.manifest.source == PluginSource::Builtin) {
      return Error::make(ErrorDomain::Internal, "BUILTIN_CONFLICT", "Cannot overwrite builtin plugin: " + id);
    }
  }
  // 运行时类型与宿主版本 preflight：拒绝时旧版本仍在原位、仍在运行
  if (const std::string rt = unsupportedRuntimeDiagnostic(verified.value().manifest.runtime.type); !rt.empty()) {
    return Error::make(ErrorDomain::Format, "UNSUPPORTED_RUNTIME", rt);
  }
  const PluginHostRequirement requirement = readPluginHostRequirementFromDir(src_dir);
  const PluginHostCompatibility compat = evaluateHostCompatibility(id, version, requirement);
  if (!compat.compatible) {
    return Error::make(ErrorDomain::Internal, "HOST_INCOMPATIBLE", compat.warning);
  }

  std::scoped_lock llk(lifecycle_mu_);
  const std::filesystem::path plugins_root = host_.dsh_home / "plugins";
  const std::filesystem::path dst_dir = plugins_root / utf::utf8ToWide(id);
  std::error_code ec;
  const auto src_canon = std::filesystem::weakly_canonical(src_dir, ec);
  ec.clear();
  const auto dst_canon = std::filesystem::weakly_canonical(dst_dir, ec);
  ec.clear();
  if (src_canon != dst_canon) {
    auto replaced = replaceInstalledBundleLocked(id, src_dir, enable_immediately);
    if (!replaced) return replaced.error();
    return id;
  }

  // 源目录就是已安装目录（就地开发）：不替换文件，仅刷新实例
  deactivateOneById(id, PluginState::Disabled);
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
    e.host_requirement = requirement;
    e.host_compat = compat;
    e.effective_config = resolveEffectiveConfig(e.manifest, e.user_config);
    if (!existed) registration_order_.push_back(id);
  }
  if (enable_immediately) {
    auto r = setPluginEnabled(id, true);
    if (!r) return r.error();
  }
  return id;
}

Result<void> PluginManager::replaceInstalledBundleLocked(const std::string& id,
                                                         const std::filesystem::path& staged_src,
                                                         bool enable_after) {
  const std::filesystem::path plugins_root = host_.dsh_home / "plugins";
  const std::filesystem::path dst_dir = plugins_root / utf::utf8ToWide(id);
  const std::filesystem::path hist_dir = pluginHistoryRoot(host_.dsh_home) / utf::utf8ToWide(id);
  const std::filesystem::path pending_dir = hist_dir / L"pending";
  const std::filesystem::path last_good_dir = hist_dir / L"last-good";
  std::error_code ec;

  bool existed = false;
  bool had_entry_before = false;
  std::string old_version;
  bool old_enabled = false;
  std::string old_last_good;
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(id);
    had_entry_before = it != entries_.end();
    existed = had_entry_before && it->second.manifest.source == PluginSource::Bundle &&
              std::filesystem::is_directory(compat::toNativeLongPath(dst_dir), ec);
    if (existed) {
      old_version = it->second.manifest.version;
      old_enabled = it->second.enabled_intent;
      old_last_good = it->second.last_good_version;
    }
  }

  // 先停用旧实例：释放 Windows 原生二进制映像锁与 WebView 句柄后才能替换目录
  deactivateOneById(id, PluginState::Disabled);

  // dst_touched 仅在真正开始替换目录（步骤 3）后置位：步骤 1/2 失败时旧目录必须原样保留，绝不能删除
  bool dst_touched = false;

  // 失败恢复：未触碰 dst 时只需清理备份并恢复旧实例；已替换时从 pending 放回旧版本、重载并恢复配置与启用意图
  auto restore_old = [&]() -> std::string {
    std::error_code rec;
    if (!dst_touched) {
      std::filesystem::remove_all(compat::toNativeLongPath(pending_dir), rec);
      if (existed && old_enabled) {
        auto rr = setPluginEnabled(id, true);
        if (!rr) return "previous version could not be re-enabled: " + rr.error().message;
      }
      return {};
    }
    std::filesystem::remove_all(compat::toNativeLongPath(dst_dir), rec);
    if (existed) {
      if (!copyDirectoryRecursive(pending_dir, dst_dir, rec)) {
        // 恢复也失败时保留 pending 备份供人工恢复
        return "restoring the previous version failed: " + rec.message() + " (backup kept at " +
               utf::wideToUtf8(pending_dir.wstring()) + ")";
      }
      auto parsed_old = loadBundleFromDirectory(dst_dir);
      if (!parsed_old) return "restoring the previous version failed: " + parsed_old.error().message;
      const std::string restored_version = parsed_old.value().manifest.version;
      PluginHostRequirement restored_req = readPluginHostRequirementFromDir(dst_dir);
      PluginHostCompatibility restored_compat = evaluateHostCompatibility(id, restored_version, restored_req);
      {
        std::scoped_lock lk(mu_);
        auto& e = entries_[id];
        e.installed = true;
        e.manifest = std::move(parsed_old.value().manifest);
        e.bundle_dir = dst_dir;
        e.factory = std::move(parsed_old.value().factory);
        e.host_requirement = std::move(restored_req);
        e.host_compat = restored_compat;
        e.last_good_version = old_last_good;
        e.enabled_intent = old_enabled;
        e.state = PluginState::Disabled;
        e.last_error.clear();
        e.effective_config = resolveEffectiveConfig(e.manifest, e.user_config);
      }
      std::filesystem::remove_all(compat::toNativeLongPath(pending_dir), rec);
      if (old_enabled) {
        auto rr = setPluginEnabled(id, true);
        if (!rr) return "previous version restored but could not be re-enabled: " + rr.error().message;
      }
      return {};
    }
    // 全新安装失败：清理半成品条目（仅当安装前不存在该条目）
    {
      std::scoped_lock lk(mu_);
      if (!had_entry_before) {
        entries_.erase(id);
        registration_order_.erase(std::remove(registration_order_.begin(), registration_order_.end(), id),
                                  registration_order_.end());
      }
    }
    std::filesystem::remove_all(compat::toNativeLongPath(pending_dir), rec);
    return {};
  };

  // 在失败返回前恢复旧版本，并在错误文案里说明恢复结果
  auto finish_failure = [&](Error err) -> Error {
    const std::string detail = restore_old();
    if (!detail.empty()) err.message += "; " + detail;
    else if (existed) err.message += "; previous version restored";
    return err;
  };

  // 1) 新版本先复制到插件根下的同卷暂存目录；失败时旧目录完全未动
  const std::filesystem::path new_stage =
      plugins_root / (".stage-" + id + "-" + crypto::randomUuidV4().substr(0, 8));
  StageCleanupGuard new_stage_guard{new_stage};
  if (!copyDirectoryRecursive(staged_src, new_stage, ec)) {
    return finish_failure(Error::make(ErrorDomain::Io, "COPY_BUNDLE_FAILED", ec.message()));
  }

  // 2) 当前版本备份到 history/<id>/pending；不覆盖既有 last-good，失败后仍可回滚到更早版本
  if (existed) {
    std::filesystem::remove_all(compat::toNativeLongPath(pending_dir), ec);
    if (ec) {
      return finish_failure(Error::make(ErrorDomain::Io, "COPY_BUNDLE_FAILED",
                                        "Cannot clear the previous update backup: " + ec.message()));
    }
    if (!copyDirectoryRecursive(dst_dir, pending_dir, ec)) {
      return finish_failure(
          Error::make(ErrorDomain::Io, "COPY_BUNDLE_FAILED", "Cannot back up the installed version: " + ec.message()));
    }
  }

  // 3) 原子切换：同卷 rename，失败回退为复制；从这里起 dst 可能已被破坏，失败必须走 pending 恢复
  dst_touched = true;
  std::filesystem::remove_all(compat::toNativeLongPath(dst_dir), ec);
  if (ec) {
    return finish_failure(Error::make(ErrorDomain::Io, "INSTALL_DIRECTORY_FAILED",
                                      "Cannot remove the installed version: " + ec.message()));
  }
  std::filesystem::rename(new_stage, dst_dir, ec);
  if (ec) {
    ec.clear();
    if (!copyDirectoryRecursive(new_stage, dst_dir, ec)) {
      return finish_failure(Error::make(ErrorDomain::Io, "INSTALL_DIRECTORY_FAILED", ec.message()));
    }
    std::filesystem::remove_all(compat::toNativeLongPath(new_stage), ec);
    ec.clear();
  } else {
    new_stage_guard.path.clear();
  }

  // 4) 重新加载新版本；任何一步失败都恢复旧版本
  auto parsed = loadBundleFromDirectory(dst_dir);
  if (!parsed) return finish_failure(parsed.error());
  const std::string new_version = parsed.value().manifest.version;
  PluginHostRequirement new_req = readPluginHostRequirementFromDir(dst_dir);
  PluginHostCompatibility new_compat = evaluateHostCompatibility(id, new_version, new_req);
  {
    std::scoped_lock lk(mu_);
    const bool had = entries_.contains(id);
    auto& e = entries_[id];
    e.installed = true;
    e.manifest = std::move(parsed.value().manifest);
    e.bundle_dir = dst_dir;
    e.factory = std::move(parsed.value().factory);
    e.host_requirement = std::move(new_req);
    e.host_compat = std::move(new_compat);
    e.state = PluginState::Disabled;
    e.last_error.clear();
    if (existed) e.enabled_intent = old_enabled;
    e.effective_config = resolveEffectiveConfig(e.manifest, e.user_config);
    if (!had) registration_order_.push_back(id);
  }

  // 5) 按调用方要求启用（更新/回滚保持原启用意图）
  if (enable_after) {
    auto r = setPluginEnabled(id, true);
    if (!r) return finish_failure(r.error());
  }

  // 6) 成功：旧版本晋升为 last-good；同版本重装保留既有 last-good
  if (existed && old_version != new_version) {
    std::filesystem::remove_all(compat::toNativeLongPath(last_good_dir), ec);
    ec.clear();
    std::filesystem::rename(pending_dir, last_good_dir, ec);
    if (ec) {
      ec.clear();
      if (copyDirectoryRecursive(pending_dir, last_good_dir, ec)) {
        std::filesystem::remove_all(compat::toNativeLongPath(pending_dir), ec);
      }
      ec.clear();
    }
    std::scoped_lock lk(mu_);
    if (auto it = entries_.find(id); it != entries_.end()) it->second.last_good_version = old_version;
  } else {
    std::filesystem::remove_all(compat::toNativeLongPath(pending_dir), ec);
  }
  return Result<void>::success();
}

PluginHostCompatibility PluginManager::evaluateHostCompatibility(
    const std::string& id, const std::string& version, const PluginHostRequirement& requirement) const {
  return evaluatePluginHostCompatibility(id, version, requirement, readVersionExemptions(host_.dsh_home).exemptions);
}

Result<PluginUpdateInfo> PluginManager::updateBundleFromDirectory(const std::filesystem::path& src_dir) {
  auto verified = loadBundleFromDirectory(src_dir);
  if (!verified) return verified.error();
  const std::string id = verified.value().manifest.id;
  const std::string target_version = verified.value().manifest.version;
  if (const std::string rt = unsupportedRuntimeDiagnostic(verified.value().manifest.runtime.type); !rt.empty()) {
    return Error::make(ErrorDomain::Format, "UNSUPPORTED_RUNTIME", rt);
  }
  const PluginHostRequirement requirement = readPluginHostRequirementFromDir(src_dir);
  const PluginHostCompatibility compat = evaluateHostCompatibility(id, target_version, requirement);
  if (!compat.compatible) return Error::make(ErrorDomain::Internal, "HOST_INCOMPATIBLE", compat.warning);

  std::scoped_lock llk(lifecycle_mu_);
  std::string from_version;
  bool was_enabled = false;
  {
    std::scoped_lock lk(mu_);
    std::error_code ec;
    auto it = entries_.find(id);
    if (it == entries_.end() || it->second.manifest.source != PluginSource::Bundle || !it->second.installed ||
        it->second.bundle_dir.empty() || !std::filesystem::is_directory(compat::toNativeLongPath(it->second.bundle_dir), ec)) {
      return Error::make(ErrorDomain::Internal, "NOT_UPDATABLE",
                         id + " is not a third-party bundle installed in this profile");
    }
    from_version = it->second.manifest.version;
    was_enabled = it->second.enabled_intent;
  }
  if (!isExactPluginVersion(from_version)) {
    return Error::make(ErrorDomain::Format, "NOT_UPDATABLE", id + " declares no semver version");
  }
  if (!isExactPluginVersion(target_version) || compareExactPluginVersion(target_version, from_version) <= 0) {
    return Error::make(ErrorDomain::Format, "NOT_UPDATABLE",
                       target_version + " is not a version newer than the installed " + from_version);
  }
  auto replaced = replaceInstalledBundleLocked(id, src_dir, was_enabled);
  if (!replaced) return replaced.error();
  return PluginUpdateInfo{id, from_version, target_version};
}

Result<PluginUpdateInfo> PluginManager::updateBundleFromPackage(const std::filesystem::path& pkg_path) {
  auto preview = inspectPackageFile(pkg_path);
  if (!preview) return preview.error();
  const auto& info = preview.value();
  if (!info.platform_supported) {
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED_PLATFORM",
                       "Package does not contain native binary for " + info.current_platform);
  }
  if (!info.runtime_diagnostic.empty()) {
    return Error::make(ErrorDomain::Format, "UNSUPPORTED_RUNTIME", info.runtime_diagnostic);
  }
  if (!info.host_compatibility.compatible) {
    return Error::make(ErrorDomain::Internal, "HOST_INCOMPATIBLE", info.host_compatibility.warning);
  }
  const std::string id = info.manifest.id;
  const std::string target_version = info.manifest.version;

  // 先在未解压前确认可更新（已安装、语义化版本且严格更新），再进入与目录更新共用的流程
  {
    std::scoped_lock lk(mu_);
    std::error_code ec;
    auto it = entries_.find(id);
    if (it == entries_.end() || it->second.manifest.source != PluginSource::Bundle || !it->second.installed ||
        it->second.bundle_dir.empty() || !std::filesystem::is_directory(compat::toNativeLongPath(it->second.bundle_dir), ec)) {
      return Error::make(ErrorDomain::Internal, "NOT_UPDATABLE",
                         id + " is not a third-party bundle installed in this profile");
    }
    const std::string& from_version = it->second.manifest.version;
    if (!isExactPluginVersion(from_version)) {
      return Error::make(ErrorDomain::Format, "NOT_UPDATABLE", id + " declares no semver version");
    }
    if (!isExactPluginVersion(target_version) || compareExactPluginVersion(target_version, from_version) <= 0) {
      return Error::make(ErrorDomain::Format, "NOT_UPDATABLE",
                         target_version + " is not a version newer than the installed " + from_version);
    }
  }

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
  return updateBundleFromDirectory(stage_dir);
}

Result<PluginUpdateInfo> PluginManager::rollbackBundle(std::string_view id) {
  const std::string target_id(id);
  std::scoped_lock llk(lifecycle_mu_);
  std::string from_version;
  std::string last_good;
  bool was_enabled = false;
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(target_id);
    if (it == entries_.end() || it->second.manifest.source != PluginSource::Bundle) {
      return Error::make(ErrorDomain::Internal, "NOT_UPDATABLE",
                         target_id + " is not a third-party bundle installed in this profile");
    }
    from_version = it->second.manifest.version;
    last_good = it->second.last_good_version;
    was_enabled = it->second.enabled_intent;
  }
  if (last_good.empty() || last_good == from_version) {
    return Error::make(ErrorDomain::Internal, "NO_ROLLBACK",
                       "No previous version of " + target_id + " is available to roll back to");
  }
  const std::filesystem::path last_good_dir =
      pluginHistoryRoot(host_.dsh_home) / utf::utf8ToWide(target_id) / L"last-good";
  auto verified = loadBundleFromDirectory(last_good_dir);
  if (!verified) {
    return Error::make(ErrorDomain::Internal, "ROLLBACK_UNAVAILABLE",
                       "Last-good bundle for " + target_id + " is not readable: " + verified.error().message);
  }
  if (verified.value().manifest.id != target_id || verified.value().manifest.version != last_good) {
    return Error::make(ErrorDomain::Internal, "ROLLBACK_UNAVAILABLE",
                       "Last-good bundle for " + target_id + " does not match the recorded version " + last_good);
  }
  if (const std::string rt = unsupportedRuntimeDiagnostic(verified.value().manifest.runtime.type); !rt.empty()) {
    return Error::make(ErrorDomain::Format, "UNSUPPORTED_RUNTIME", rt);
  }
  const PluginHostRequirement requirement = readPluginHostRequirementFromDir(last_good_dir);
  const PluginHostCompatibility compat = evaluateHostCompatibility(target_id, last_good, requirement);
  if (!compat.compatible) {
    return Error::make(ErrorDomain::Internal, "HOST_INCOMPATIBLE", compat.warning);
  }

  // 回滚也走同一替换流程：当前版本备份为 pending，成功后成为新的 last-good（可再次切回）
  const std::filesystem::path plugins_root = host_.dsh_home / "plugins";
  const std::filesystem::path stage_dir = plugins_root / (".stage-" + target_id + "-" + crypto::randomUuidV4().substr(0, 8));
  StageCleanupGuard stage_guard{stage_dir};
  std::error_code ec;
  if (!copyDirectoryRecursive(last_good_dir, stage_dir, ec)) {
    return Error::make(ErrorDomain::Io, "ROLLBACK_FAILED", "Cannot stage the last-good bundle: " + ec.message());
  }
  auto replaced = replaceInstalledBundleLocked(target_id, stage_dir, was_enabled);
  if (!replaced) return replaced.error();
  return PluginUpdateInfo{target_id, from_version, last_good};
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
  // 卸载同时清除该插件的 last-good/pending 历史，避免残留版本影响后续全新安装
  std::filesystem::remove_all(compat::toNativeLongPath(pluginHistoryRoot(host_.dsh_home) / utf::utf8ToWide(std::string(id))), ec);
  if (purge_data) {
    // 仅清理原生隔离插件数据目录，不触碰共享数据根下的 $DSH_HOME/plugin-data/<id>
    std::filesystem::remove_all(compat::nativeDataDir(host_.dsh_home) / "plugin-data" / utf::utf8ToWide(id), ec);
  }
  return Result<void>::success();
}

}  // namespace dsh::plugin
