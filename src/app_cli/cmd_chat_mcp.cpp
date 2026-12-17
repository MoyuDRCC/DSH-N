#include "app_cli/cli_commands.h"

#include "agent/agent_loop.h"
#include "agent/multi/schedule_service.h"
#include "agent/multi/session_turn_pump.h"
#include "agent/preset_registry.h"
#include "agent/session_manager.h"
#include "base/crypto.h"
#include "base/event_bus.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/attachments.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "compat/paths.h"
#include "compat/session_store.h"
#include "exec/tools/builtin_tools.h"
#include "exec/runtime/job_manager.h"
#include "exec/world/local_world.h"
#include "exec/world/observed_files.h"
#include "exec/world/world_registry.h"
#include "llm/provider.h"
#include "net/http_transport.h"
#include "plugin/builtins/builtin_plugins.h"
#include "plugin/plugin_manager.h"
#include "plugin/services/mcp_manager_service.h"
#include "proto/mcp_probe.h"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

namespace dsh::cli {

namespace {

struct ScopedTempDir {
  std::filesystem::path path;
  explicit ScopedTempDir(const std::string& prefix) {
    path = std::filesystem::temp_directory_path() /
           (prefix + dsh::crypto::randomUuidV4().substr(0, 8));
    std::filesystem::create_directories(path);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

// 命令行交互门禁：支持在交互式终端读取 ask_user_question 用户选项输入
class CliInteractionGate final : public dsh::agent::IUserInteractionGate {
public:
  explicit CliInteractionGate(bool interactive) : interactive_(interactive) {}

  dsh::agent::UserQuestionResponse askQuestions(
      std::string_view /*session_id*/,
      std::string_view /*call_id*/,
      const std::vector<dsh::agent::UserQuestionItem>& questions,
      std::stop_token stop) override {
    dsh::agent::UserQuestionResponse resp;
    if (!interactive_ || stop.stop_requested()) {
      resp.cancelled = true;
      return resp;
    }
    resp.answers.resize(questions.size());
    for (size_t i = 0; i < questions.size(); ++i) {
      if (stop.stop_requested()) {
        resp.cancelled = true;
        return resp;
      }
      const auto& q = questions[i];
      std::cout << "\n[Question " << (i + 1) << "/" << questions.size() << "] ";
      if (!q.header.empty()) std::cout << "[" << q.header << "] ";
      std::cout << q.question << "\n";
      for (size_t k = 0; k < q.options.size(); ++k) {
        std::cout << "  " << (k + 1) << ") " << q.options[k].label;
        if (!q.options[k].description.empty()) std::cout << " — " << q.options[k].description;
        std::cout << "\n";
      }
      std::cout << "Select option number or type custom answer: " << std::flush;
      std::string line;
      if (!std::getline(std::cin, line)) {
        resp.cancelled = true;
        return resp;
      }
      const int choice = std::atoi(line.c_str());
      if (choice >= 1 && static_cast<size_t>(choice) <= q.options.size()) {
        resp.answers[i].push_back(q.options[static_cast<size_t>(choice - 1)].label);
      } else if (!line.empty()) {
        resp.answers[i].push_back(line);
      }
    }
    return resp;
  }

private:
  bool interactive_ = false;
};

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

}  // namespace

int cmdChat(int argc, char** argv) {
  std::string prompt;
  std::string provider_id;
  std::string model_id;
  std::string effort;
  std::string preset;
  std::filesystem::path cwd = std::filesystem::current_path();
  bool with_tools = false;
  bool allow_mutating = false;
  bool plan_mode = false;
  bool interactive = false;

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--provider" && i + 1 < argc) {
      provider_id = argv[++i];
    } else if (arg == "--model" && i + 1 < argc) {
      model_id = argv[++i];
    } else if (arg == "--effort" && i + 1 < argc) {
      effort = argv[++i];
    } else if (arg == "--preset" && i + 1 < argc) {
      preset = argv[++i];
    } else if (arg == "--cwd" && i + 1 < argc) {
      cwd = std::filesystem::path(dsh::utf::utf8ToWide(argv[++i]));
    } else if (arg == "--with-tools") {
      with_tools = true;
    } else if (arg == "--allow-mutating") {
      allow_mutating = true;
    } else if (arg == "--plan") {
      plan_mode = true;
    } else if (arg == "--interactive") {
      interactive = true;
    } else if (prompt.empty()) {
      prompt = std::string(arg);
    }
  }
  if (prompt.empty()) {
    std::cerr << "Usage: dsh_cli --chat \"<prompt>\" [--provider P] [--model M] [--effort E] [--with-tools]\n";
    return 2;
  }

  const auto home = dsh::compat::resolveDshHome();
  auto cfg_store = std::make_shared<dsh::compat::ConfigStore>(home);
  auto cfg_res = cfg_store->load();
  if (!cfg_res) {
    std::cerr << "Config load failed: " << cfg_res.error().message << '\n';
    return 1;
  }
  const auto& cfg = cfg_res.value();
  if (provider_id.empty()) provider_id = cfg.default_provider;
  if (model_id.empty()) model_id = cfg.default_model;
  if (effort.empty()) effort = cfg.default_reasoning_effort;
  dsh::agent::AgentPresetRegistry::shared().reloadUserPresets(home);

  auto creds = std::make_shared<dsh::compat::CredentialStore>(home);
  auto http = std::shared_ptr<dsh::net::IHttpTransport>(dsh::net::createDefaultHttpTransport());
  auto providers = std::make_shared<dsh::llm::ProviderRegistry>(http, creds);
  providers->loadFromConfig(cfg);

  if (!providers->find(provider_id)) {
    std::cerr << "Provider not found: " << provider_id << '\n';
    return 2;
  }

  ScopedTempDir tmp("dsh_n_cli_chat_");
  auto store = std::make_shared<dsh::compat::SessionStore>(tmp.path / "sessions");
  auto att = std::make_shared<dsh::compat::AttachmentStore>(tmp.path);
  providers->setAttachmentContext(att, home);
  providers->loadFromConfig(cfg);
  auto bus = std::make_shared<dsh::EventBus>();
  auto tools = std::make_shared<dsh::agent::ToolRegistry>();
  auto slash_cmds = std::make_shared<dsh::agent::SlashCommandRegistry>();
  const auto sandbox_mode = allow_mutating ? dsh::agent::SandboxMode::WorkspaceWrite
                                           : dsh::agent::SandboxMode::ReadOnly;
  auto worlds = std::make_shared<dsh::exec::WorldRegistry>(sandbox_mode);

  auto session_mgr = std::make_shared<dsh::agent::SessionManager>(store, providers, tools, att, bus, 2);
  session_mgr->setWorldResolver([worlds](std::string_view sid, std::string_view ws) {
    return worlds->resolve(sid, ws);
  });
  CliInteractionGate cli_gate(interactive);
  session_mgr->setInteractionGate(&cli_gate);
  dsh::ThreadPool cli_pool(2);
  auto turn_pump = std::make_shared<dsh::agent::SessionTurnPump>(session_mgr, bus, cli_pool);
  session_mgr->setWakeupDriver(turn_pump);
  auto schedule_svc = std::make_shared<dsh::agent::ScheduleService>(tmp.path / "storages", bus);
  schedule_svc->bindWakeupDriver(turn_pump);

  if (with_tools) {
    auto world = std::make_shared<dsh::exec::LocalWorld>(cwd, sandbox_mode);
    dsh::exec::registerBuiltinTools(*tools, world, http, schedule_svc, session_mgr);
  }

  dsh::plugin::PluginHostServices phost;
  phost.dsh_home = home;
  phost.bus = bus;
  phost.tools = tools;
  phost.slash_commands = slash_cmds;
  phost.worlds = worlds;
  phost.session_mgr = session_mgr;
  phost.session_store = store;
  phost.config_store = cfg_store;
  phost.cred_store = creds;
  phost.providers = providers;
  phost.http = http;
  phost.thread_pool = &cli_pool;
  dsh::plugin::PluginManager plugin_mgr(std::move(phost));
  if (with_tools) {
    dsh::plugin::registerHeadlessBuiltinPlugins(plugin_mgr, cfg);
    plugin_mgr.discoverBundles();
    plugin_mgr.applySavedStates(cfg.plugins);
    plugin_mgr.startAll();
  }

  dsh::exec::BackgroundJobManager::shared().setCompletionNotifier(
      [&cli_pool, pump = std::weak_ptr<dsh::agent::SessionTurnPump>(turn_pump)](const dsh::exec::JobView& job) {
        cli_pool.post([pump, job]() {
          if (auto p = pump.lock()) {
            p->notifyBackgroundJobExited(
                job.session_id, job.job_id, job.exit_code, job.description, job.combined_output_preview);
          }
        });
      });
  dsh::exec::BackgroundJobManager::shared().setOutputReadHook(
      [pump = std::weak_ptr<dsh::agent::SessionTurnPump>(turn_pump)](
          std::string_view sid, std::string_view jid, bool settled) {
        if (auto p = pump.lock()) {
          p->onJobOutputRead(sid, jid, settled);
        }
      });

  struct CliRuntimeGuard {
    std::shared_ptr<dsh::agent::ScheduleService>& sched;
    std::shared_ptr<dsh::agent::SessionTurnPump>& pump;
    dsh::ThreadPool& pool;
    dsh::plugin::PluginManager& pmgr;
    std::string session_id;
    ~CliRuntimeGuard() {
      if (sched) sched->stop();
      if (pump) pump->stop();
      dsh::exec::BackgroundJobManager::shared().setCompletionNotifier(nullptr);
      dsh::exec::BackgroundJobManager::shared().setOutputReadHook(nullptr);
      dsh::exec::BackgroundJobManager::shared().shutdownAll();
      if (!session_id.empty()) dsh::exec::ObservedFileTracker::shared().clearSession(session_id);
      pmgr.shutdownAll();
      pool.shutdown();
    }
  };

  dsh::compat::SessionHeader hdr;
  hdr.id = dsh::crypto::randomUuidV4();
  CliRuntimeGuard runtime_guard{schedule_svc, turn_pump, cli_pool, plugin_mgr, hdr.id};
  if (preset.empty()) {
    preset = dsh::agent::AgentPresetRegistry::shared().resolveEffectiveDefault(
        cfg.default_agent_preset, cfg.show_code_work_view);
  } else {
    auto found_preset = dsh::agent::AgentPresetRegistry::shared().find(preset);
    if (!found_preset.has_value() || found_preset->isBroken()) {
      std::cerr << "Invalid preset '" << preset << "': "
                << (found_preset ? found_preset->broken_reason : "not found") << '\n';
      return 2;
    }
    preset = found_preset->id;
  }
  hdr.created_at_ms = dsh::nowEpochMs();
  hdr.cwd = dsh::utf::wideToUtf8(cwd.wstring());
  hdr.agent_preset = preset;

  dsh::agent::AgentOptions opts;
  opts.selection.provider = provider_id;
  opts.selection.model = model_id;
  opts.selection.reasoning_effort = effort;
  if (auto mdef = providers->findModelDefinition(provider_id, model_id)) {
    opts.selection.max_tokens = mdef->max_tokens;
  }
  if (cfg.auto_compact_tokens > 0) {
    opts.context_gov.auto_compact_trigger_tokens = cfg.auto_compact_tokens;
  }
  opts.workspace_root = *hdr.cwd;
  opts.preset = preset;
  opts.plan_mode = plan_mode;
  opts.disable_progress_updates = cfg.progress_updates_disabled;
  opts.interaction_gate = &cli_gate;
  opts.max_steps_per_turn = with_tools ? std::max<int>(cfg.max_agent_steps, 24) : 2;

  auto loop_res = session_mgr->createAndAttach(hdr, opts);
  if (!loop_res) {
    std::cerr << "Failed to initialize session: " << loop_res.error().message << '\n';
    return 1;
  }
  auto loop = loop_res.value();

  loop->setApprovalCallback([allow_mutating](const dsh::agent::ToolPreExecuteContext& pre,
                                             std::string& deny_reason) -> bool {
    if (!pre.is_mutating || allow_mutating) return true;
    deny_reason = "Mutating tools disabled in safe CLI --chat mode";
    return false;
  });

  bool in_thinking = false;
  bool in_text = false;
  int tool_calls = 0;

  loop->setListener([&](const dsh::agent::StreamUpdate& u) {
    if (u.kind == dsh::agent::StreamUpdate::Kind::ReasoningDelta) {
      if (!in_thinking) {
        std::cout << "\n[Thinking] ";
        in_thinking = true;
        in_text = false;
      }
      std::cout << u.text << std::flush;
    } else if (u.kind == dsh::agent::StreamUpdate::Kind::TextDelta) {
      if (!in_text) {
        std::cout << "\n[Answer] ";
        in_text = true;
        in_thinking = false;
      }
      std::cout << u.text << std::flush;
    } else if (u.kind == dsh::agent::StreamUpdate::Kind::ToolCallStarted) {
      ++tool_calls;
      std::cout << "\n[ToolCall] " << u.tool_name << " (" << u.call_id << ")" << std::flush;
      in_thinking = false;
      in_text = false;
    } else if (u.kind == dsh::agent::StreamUpdate::Kind::ToolCallFinished) {
      std::cout << "\n[ToolResult] " << u.tool_name
                << (u.is_error ? " [ERROR]" : " [OK]") << std::flush;
    }
  });

  std::cout << "[DSH-N Live Chat] provider=" << provider_id
            << " model=" << model_id
            << " effort=" << effort
            << " tools=" << (with_tools ? "on" : "off") << '\n';

  std::stop_source ss;
  if (with_tools) {
    // 等待已启用的 MCP 服务器首轮连接收敛，避免首轮对话或 MCP 斜杠命令遗漏工具
    if (auto mcp_mgr = plugin_mgr.services().get<dsh::plugin::McpManagerService>()) {
      (void)mcp_mgr->whenSettled(ss.get_token(), 10'000);
    }
  }

  const auto t0 = std::chrono::steady_clock::now();
  if (!prompt.empty() && prompt.front() == '/') {
    if (auto dispatched = slash_cmds->tryDispatch(prompt, loop->makeSessionRef()); dispatched.has_value()) {
      if (!*dispatched) {
        std::cerr << "[SlashError] " << dispatched->error().message << '\n';
        return 1;
      }
      if (dispatched->value().kind == dsh::agent::SlashCommandOutcome::Kind::HandledLocally) {
        std::cout << dispatched->value().message_or_prompt << '\n';
        return 0;
      }
      prompt = dispatched->value().message_or_prompt;
    }
  }

  loop->enqueueMessage(prompt, dsh::agent::InboxTarget::NextTurn);
  auto res = loop->runPendingTurns(ss.get_token());
  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
  std::cout << '\n';

  if (!res) {
    std::cerr << "[ERROR] [" << res.error().code << "] " << res.error().message
              << " (elapsed=" << elapsed_ms << "ms)\n";
    return 1;
  }

  std::cout << "[Stats] status=ok elapsed_ms=" << elapsed_ms
            << " tool_calls=" << tool_calls
            << " events=" << loop->eventCount() << '\n';
  return 0;
}

int cmdTestMcp(int argc, char** argv) {
  std::string target_name;
  if (argc >= 3) target_name = argv[2];

  const auto home = dsh::compat::resolveDshHome();
  dsh::compat::ConfigStore cfg_store(home);
  auto cfg_res = cfg_store.load();
  if (!cfg_res) {
    std::cerr << "Config load failed: " << cfg_res.error().message << '\n';
    return 1;
  }
  const auto& servers = cfg_res.value().mcp_servers;
  if (servers.empty()) {
    std::cout << "No MCP servers configured in cordis.patch.yml.\n";
    return 0;
  }

  auto http = std::shared_ptr<dsh::net::IHttpTransport>(dsh::net::createDefaultHttpTransport());
  auto creds = std::make_shared<dsh::compat::CredentialStore>(home);
  int tested = 0;
  int failed = 0;
  for (const auto& s : servers) {
    if (!target_name.empty() && s.name != target_name) continue;
    ++tested;
    std::cout << "[MCP Test] server=" << s.name << " transport=" << s.transport
              << " target=" << (s.transport == "stdio" ? s.command : s.url) << '\n';

    // 复用统一隔离探活管线（10s 总预算 / 最多 16 页 / 最多 512 个工具名）
    const auto pr = dsh::proto::probeMcpServer(s, http, creds);
    if (!pr.ok) {
      std::cerr << "  [FAIL] [stage=" << pr.stage << "] " << pr.error
                << " (" << pr.duration_ms << "ms)\n";
      if (pr.missing_credentials) {
        std::cerr << "    hint: missing required credentials\n";
      }
      if (pr.auth_reason.has_value()) {
        std::cerr << "    hint: OAuth authorization required ("
                  << dsh::proto::mcpAuthorizationReasonName(*pr.auth_reason) << ")\n";
      }
      ++failed;
      continue;
    }

    std::cout << "  [OK] listed " << pr.tool_names.size() << " tools"
              << (pr.truncated ? " (truncated)" : "")
              << " in " << pr.duration_ms << "ms:\n";
    for (const auto& tool_name : pr.tool_names) {
      std::cout << "    - " << tool_name << '\n';
    }
  }

  if (tested == 0) {
    std::cerr << "MCP server not found: " << target_name << '\n';
    return 2;
  }
  return failed == 0 ? 0 : 1;
}

int cmdPlugins(int argc, char** argv) {
  std::string sub = "list";
  std::string target_id;
  if (argc >= 3) sub = argv[2];
  if (argc >= 4) target_id = argv[3];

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
  // 仅对 install 按需拉起 connector-runtime（供上游技能预热与启用）；
  // list/inspect/pack/uninstall 与启停操作跳过全量 startAll()，避免无谓拉起用户 MCP 与 CLI 探活子进程
  if (sub == "install") {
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
              << "  -  " << p.manifest.name_zh << '\n';
  }
  return 0;
}

}  // namespace dsh::cli
