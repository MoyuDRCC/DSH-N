#include "app_cli/cli_commands.h"

#include "agent/session_manager.h"
#include "agent/tool.h"
#include "base/event_bus.h"
#include "base/thread_pool.h"
#include "base/utf.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "compat/paths.h"
#include "compat/session_store.h"
#include "exec/world/world_registry.h"
#include "llm/provider.h"
#include "net/http_transport.h"
#include "plugin/builtins/builtin_plugins.h"
#include "plugin/plugin_manager.h"

#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

namespace dsh::cli {
namespace {

// 按键合并插件状态并落盘：完整保留未在 CLI 注册的桌面端内置插件配置（如 computer-use / voice-input），
// 仅在外部插件包卸载成功且 erased_id 非空时移除对应记录
bool mergeAndSavePluginStates(const std::shared_ptr<dsh::compat::ConfigStore>& cfg_store,
                              dsh::compat::NativeUiConfig& cfg,
                              const dsh::plugin::PluginManager& mgr,
                              std::string_view erased_id = {}) {
  for (auto& [id, state] : mgr.exportSavedStates()) {
    cfg.plugins[id] = std::move(state);
  }
  if (!erased_id.empty()) {
    cfg.plugins.erase(std::string(erased_id));
  }
  auto saved = cfg_store->save(cfg);
  if (!saved) {
    std::cerr << "[FAIL] Failed to save config: " << saved.error().message << '\n';
    return false;
  }
  return true;
}

// 对齐 rc.4 apps/cli/src/plugin.ts versionCommand：allow-version / revoke-version / version-exemptions
int cmdPluginVersionExemptions(const std::string& sub, int argc, char** argv) {
  const auto home = dsh::compat::resolveDshHome();
  std::string package_version;
  std::string runtime_version;
  bool accept_risk = false;
  std::string parse_error;
  for (int i = 3; i < argc && parse_error.empty(); ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--accept-risk" && sub == "allow-version" && !accept_risk) {
      accept_risk = true;
    } else if (arg == "--dsh-version" && runtime_version.empty()) {
      if (i + 1 < argc) runtime_version = argv[++i];
      else parse_error = "unexpected argument " + std::string(arg);
    } else if (arg.starts_with("--dsh-version=") && runtime_version.empty()) {
      runtime_version = std::string(arg.substr(std::string_view("--dsh-version=").size()));
    } else if (!arg.empty() && arg.front() != '-' && package_version.empty()) {
      package_version = std::string(arg);
    } else {
      parse_error = "unexpected argument " + std::string(arg);
    }
  }
  if (parse_error.empty() && sub == "version-exemptions" && argc > 3) parse_error = "usage: dsh_cli --plugins version-exemptions";
  if (parse_error.empty() && sub != "version-exemptions") {
    if (package_version.empty() || runtime_version.empty()) {
      parse_error = "usage: dsh_cli --plugins " + sub + " <id-or-package@version> --dsh-version <exact>" +
                    (sub == "allow-version" ? " --accept-risk" : "");
    }
  }
  if (!parse_error.empty()) {
    std::cerr << "dsh: " << parse_error << '\n';
    return 1;
  }
  if (sub == "version-exemptions") {
    auto exemptions = dsh::plugin::readVersionExemptions(home);
    for (const auto& warning : exemptions.warnings) std::cerr << "dsh: warning: " << warning << '\n';
    nlohmann::json doc = nlohmann::json::object();
    for (const auto& [key, versions] : exemptions.exemptions) doc[key] = versions;
    std::cout << doc.dump(2) << '\n';
    return 0;
  }
  if (sub == "allow-version") {
    std::cerr << "dsh: warning: allowing incompatible plugin versions can break the application or corrupt data. "
                 "Approval applies only to the exact plugin and DSH versions.\n";
  }
  auto written = dsh::plugin::writeVersionExemption(home, package_version, runtime_version, sub == "allow-version",
                                                    accept_risk);
  if (!written) {
    std::cerr << "dsh: " << written.error().message << '\n';
    return 1;
  }
  std::cout << "dsh: " << (sub == "allow-version" ? "allowed " : "revoked ") << package_version << " for DSH "
            << runtime_version << '\n';
  return 0;
}

}  // namespace

int cmdPlugins(int argc, char** argv) {
  std::string sub = "list";
  std::string target_id;
  if (argc >= 3) sub = argv[2];
  if (argc >= 4) target_id = argv[3];

  if (sub == "allow-version" || sub == "revoke-version" || sub == "version-exemptions") {
    return cmdPluginVersionExemptions(sub, argc, argv);
  }
  const bool known_sub = sub == "list" || sub == "enable" || sub == "disable" || sub == "pack" || sub == "inspect" ||
                         sub == "install" || sub == "update" || sub == "rollback" || sub == "uninstall";
  if (!known_sub) {
    std::cerr << "Unknown --plugins subcommand: " << sub << '\n'
              << "Usage: dsh_cli --plugins [list | enable <id> | disable <id> | pack <dir> [-o out.dshn] | inspect <file.dshn> | install <file.dshn|dir|connector_id|pkg> | update <file.dshn|dir> | rollback <id> | uninstall <id> [--purge-data] | allow-version <id-or-package@version> --dsh-version <exact> --accept-risk | revoke-version <id-or-package@version> --dsh-version <exact> | version-exemptions]\n";
    return 2;
  }

  const auto home = dsh::compat::resolveDshHome();
  auto cfg_store = std::make_shared<dsh::compat::ConfigStore>(home);
  auto cfg_res = cfg_store->load();
  if (!cfg_res) {
    std::cerr << "Config load failed: " << cfg_res.error().message << '\n';
    return 1;
  }
  auto cfg = std::move(cfg_res.value());

  dsh::ThreadPool cli_pool(2);
  dsh::plugin::PluginHostServices phost;
  phost.dsh_home = home;
  phost.bus = std::make_shared<dsh::EventBus>();
  phost.tools = std::make_shared<dsh::agent::ToolRegistry>();
  phost.slash_commands = std::make_shared<dsh::agent::SlashCommandRegistry>();
  phost.worlds = std::make_shared<dsh::exec::WorldRegistry>();
  phost.session_store = std::make_shared<dsh::compat::SessionStore>(home / "sessions");
  phost.config_store = cfg_store;
  phost.cred_store = std::make_shared<dsh::compat::CredentialStore>(home);
  phost.http = std::shared_ptr<dsh::net::IHttpTransport>(dsh::net::createDefaultHttpTransport());
  phost.providers = std::make_shared<dsh::llm::ProviderRegistry>(phost.http, phost.cred_store);
  phost.thread_pool = &cli_pool;

  dsh::plugin::PluginManager mgr(std::move(phost));
  // 确保 cmdPlugins 所有退出分支均经由 shutdownAll() 与线程池有序关闭
  struct PluginsShutdownGuard {
    dsh::plugin::PluginManager& mgr;
    dsh::ThreadPool& pool;
    ~PluginsShutdownGuard() {
      mgr.shutdownAll();
      pool.shutdown();
    }
  } shutdown_guard{mgr, cli_pool};

  dsh::plugin::registerHeadlessBuiltinPlugins(mgr, cfg);
  mgr.discoverBundles();
  mgr.applySavedStates(cfg.plugins);
  // 仅对 install/update/rollback 按需拉起 connector-runtime（供上游技能预热与启用）；
  // list/inspect/pack/uninstall 与启停操作跳过全量 startAll()，避免无谓拉起用户 MCP 与 CLI 探活子进程
  if (sub == "install" || sub == "update" || sub == "rollback") {
    (void)mgr.setPluginEnabled("connector-runtime", true);
  }

  if (sub == "pack") {
    if (target_id.empty()) {
      std::cerr << "Usage: dsh_cli --plugins pack <plugin_dir> [-o <out.dshn>]\n";
      return 2;
    }
    const std::filesystem::path src_dir(dsh::utf::utf8ToWide(target_id));
    std::filesystem::path out_path;
    for (int i = 4; i < argc; ++i) {
      if (std::string_view(argv[i]) == "-o" && i + 1 < argc) {
        out_path = std::filesystem::path(dsh::utf::utf8ToWide(argv[++i]));
      }
    }
    if (out_path.empty()) {
      auto loaded = dsh::plugin::loadBundleFromDirectory(src_dir);
      if (!loaded) {
        std::cerr << "[FAIL] " << loaded.error().message << '\n';
        return 1;
      }
      const auto& m = loaded.value().manifest;
      out_path = src_dir.parent_path() / dsh::utf::utf8ToWide(m.id + "-" + m.version + ".dshn");
    }
    auto pr = dsh::plugin::packBundleDirectoryToDshn(src_dir, out_path);
    if (!pr) {
      std::cerr << "[FAIL] " << pr.error().message << '\n';
      return 1;
    }
    std::cout << "[OK] packed -> " << dsh::utf::wideToUtf8(out_path.wstring()) << '\n';
    return 0;
  }

  if (sub == "inspect") {
    if (target_id.empty()) {
      std::cerr << "Usage: dsh_cli --plugins inspect <file.dshn>\n";
      return 2;
    }
    auto prev = mgr.inspectPackageFile(std::filesystem::path(dsh::utf::utf8ToWide(target_id)));
    if (!prev) {
      std::cerr << "[FAIL] " << prev.error().message << '\n';
      return 1;
    }
    const auto& p = prev.value();
    std::cout << "ID: " << p.manifest.id << "  Version: " << p.manifest.version << '\n'
              << "Name: " << p.manifest.name_zh << " (" << p.manifest.name_en << ")\n"
              << "Runtime: " << (p.manifest.runtime.type.empty() ? "declarative" : p.manifest.runtime.type)
              << " (" << p.manifest.runtime.activation << ")\n"
              << "Platform (" << p.current_platform << "): " << (p.platform_supported ? "SUPPORTED" : "UNSUPPORTED") << '\n'
              << "Nav Pages: " << p.manifest.nav_pages.size() << "  Dock Tabs: " << p.manifest.dock_tabs.size() << '\n';
    std::cout << "Host (" << dsh::plugin::hostRuntimeVersion() << "): "
              << (!p.host_compatibility.compatible ? "UNSUPPORTED"
                                                   : (p.host_compatibility.exempted ? "EXEMPTED" : "SUPPORTED"))
              << '\n';
    if (!p.host_compatibility.compatible) std::cout << "  " << p.host_compatibility.warning << '\n';
    if (!p.runtime_diagnostic.empty()) std::cout << "Runtime unsupported: " << p.runtime_diagnostic << '\n';
    return 0;
  }

  if (sub == "install") {
    if (target_id.empty()) {
      std::cerr << "Usage: dsh_cli --plugins install <file.dshn | dir | connector_id | pkg>\n";
      return 2;
    }
    const std::filesystem::path p(dsh::utf::utf8ToWide(target_id));
    std::error_code ec;
    const bool is_file = std::filesystem::is_regular_file(p, ec);
    const bool is_dir = !is_file && std::filesystem::is_directory(p, ec);
    if (!is_file && !is_dir) {
      const std::string resolved = dsh::plugin::resolveOfficialPluginSpec(target_id, &mgr);
      if (!resolved.empty()) {
        if (auto info = mgr.getPluginInfo(resolved); info && info->manifest.official_connector) {
          auto ir = mgr.installOfficialConnector(
              resolved,
              [](std::string_view stage, std::string_view detail) {
                std::cout << "  [" << stage << "]";
                if (!detail.empty()) std::cout << " " << detail;
                std::cout << '\n' << std::flush;
              });
          if (!ir) {
            std::cerr << "[FAIL] " << ir.error().message << '\n';
            return 1;
          }
          auto er = mgr.setPluginEnabled(resolved, true);
          if (!mergeAndSavePluginStates(cfg_store, cfg, mgr)) {
            return 1;
          }
          if (!er) {
            std::cerr << "[FAIL] installed '" << resolved << "' but failed to enable: "
                      << er.error().message << '\n';
            return 1;
          }
          std::cout << "[OK] installed & enabled official connector '" << resolved << "'\n";
          return 0;
        }
      }
    }

    dsh::Result<std::string> res = dsh::Error::make(dsh::ErrorDomain::Io, "NOT_FOUND", "Path not found: " + target_id);
    if (is_file) {
      res = mgr.installPackageFile(p, true);
    } else if (is_dir) {
      res = mgr.installBundleFromDirectory(p, true);
    }
    if (!res) {
      std::cerr << "[FAIL] " << res.error().message << '\n';
      return 1;
    }
    if (!mergeAndSavePluginStates(cfg_store, cfg, mgr)) {
      return 1;
    }
    std::cout << "[OK] installed & enabled plugin '" << res.value() << "'\n";
    return 0;
  }

  if (sub == "update") {
    if (target_id.empty()) {
      std::cerr << "Usage: dsh_cli --plugins update <file.dshn | dir>\n";
      return 2;
    }
    const std::filesystem::path p(dsh::utf::utf8ToWide(target_id));
    std::error_code ec;
    const bool is_file = std::filesystem::is_regular_file(p, ec);
    const bool is_dir = !is_file && std::filesystem::is_directory(p, ec);
    if (!is_file && !is_dir) {
      std::cerr << "[FAIL] Path not found: " << target_id << '\n';
      return 1;
    }
    auto updated = is_file ? mgr.updateBundleFromPackage(p) : mgr.updateBundleFromDirectory(p);
    if (!updated) {
      std::cerr << "[FAIL] " << updated.error().message << '\n';
      return 1;
    }
    if (!mergeAndSavePluginStates(cfg_store, cfg, mgr)) return 1;
    std::cout << "[OK] updated plugin '" << updated.value().id << "' " << updated.value().from_version << " -> "
              << updated.value().to_version << '\n';
    return 0;
  }

  if (sub == "rollback") {
    if (target_id.empty()) {
      std::cerr << "Usage: dsh_cli --plugins rollback <plugin_id>\n";
      return 2;
    }
    auto rolled = mgr.rollbackBundle(target_id);
    if (!rolled) {
      std::cerr << "[FAIL] " << rolled.error().message << '\n';
      return 1;
    }
    if (!mergeAndSavePluginStates(cfg_store, cfg, mgr)) return 1;
    std::cout << "[OK] rolled back plugin '" << rolled.value().id << "' " << rolled.value().from_version << " -> "
              << rolled.value().to_version << '\n';
    return 0;
  }

  if (sub == "uninstall") {
    if (target_id.empty()) {
      std::cerr << "Usage: dsh_cli --plugins uninstall <plugin_id | pkg> [--purge-data]\n";
      return 2;
    }
    bool purge = false;
    for (int i = 4; i < argc; ++i) {
      if (std::string_view(argv[i]) == "--purge-data") purge = true;
    }
    const std::string resolved = dsh::plugin::resolveOfficialPluginSpec(target_id, &mgr);
    const std::string effective_id = resolved.empty() ? target_id : resolved;
    if (auto info = mgr.getPluginInfo(effective_id); info && info->manifest.official_connector) {
      auto ur = mgr.uninstallOfficialConnector(effective_id);
      if (!ur) {
        std::cerr << "[FAIL] " << ur.error().message << '\n';
        return 1;
      }
      if (!mergeAndSavePluginStates(cfg_store, cfg, mgr)) {
        return 1;
      }
      std::cout << "[OK] uninstalled official connector '" << effective_id << "'\n";
      return 0;
    }

    auto ur = mgr.uninstallBundle(effective_id, purge);
    if (!ur) {
      std::cerr << "[FAIL] " << ur.error().message << '\n';
      return 1;
    }
    if (!mergeAndSavePluginStates(cfg_store, cfg, mgr, effective_id)) {
      return 1;
    }
    std::cout << "[OK] uninstalled plugin '" << effective_id << "'" << (purge ? " (data purged)" : "") << '\n';
    return 0;
  }

  if (sub == "enable" || sub == "disable") {
    if (target_id.empty()) {
      std::cerr << "Usage: dsh_cli --plugins " << sub << " <plugin_id | pkg>\n";
      return 2;
    }
    const std::string resolved = dsh::plugin::resolveOfficialPluginSpec(target_id, &mgr);
    const std::string effective_id = resolved.empty() ? target_id : resolved;
    auto r = mgr.setPluginEnabled(effective_id, sub == "enable");
    if (!r) {
      std::cerr << "[FAIL] " << r.error().message << '\n';
      return 1;
    }
    if (!mergeAndSavePluginStates(cfg_store, cfg, mgr)) {
      return 1;
    }
    std::cout << "[OK] plugin '" << effective_id << "' -> " << (sub == "enable" ? "enabled" : "disabled") << '\n';
    return 0;
  }

  const auto list = mgr.listPlugins();
  std::cout << "DSH-N Plugins (" << list.size() << " total):\n";
  for (const auto& p : list) {
    const char* st = (p.manifest.official_connector && !p.installed)
                         ? "NOT INSTALLED"
                         : (p.enabled_intent ? "ENABLED " : "DISABLED");
    const char* src = (p.manifest.source == dsh::plugin::PluginSource::Builtin) ? "builtin" : "bundle ";
    std::cout << "  [" << st << "] " << src << "  " << p.manifest.id
              << (p.manifest.official_connector ? " (connector)" : "")
              << (p.manifest.experimental ? " (experimental)" : "")
              << (p.host_compatibility.compatible ? "" : " (host incompatible)")
              << (p.runtime_diagnostic.empty() ? "" : " (unsupported runtime)")
              << "  -  " << p.manifest.name_zh << '\n';
  }
  return 0;
}

}  // namespace dsh::cli
