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
  auto workspace_registry = std::make_shared<dsh::agent::WorkspaceRegistry>(home);
  if (auto ws_open = workspace_registry->open(); !ws_open) {
    std::cerr << "Workspace open failed: " << ws_open.error().message << '\n';
    return 1;
  }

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
    dsh::exec::registerBuiltinTools(*tools, world, http, schedule_svc, session_mgr, worlds);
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
        cfg.default_agent_preset, cfg.show_code_work_view, cfg.legacy_enabled.value_or(false),
        cfg.deployment_agent_preset, cfg.chat_enabled.value_or(false));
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
  dsh::agent::applyCompactionBasicConfig(opts.context_gov, cfg.compaction_basic, cfg.compaction_basic_valid,
                                          cfg.compaction_basic_error);
  opts.workspace_root = *hdr.cwd;
  opts.workspace_registry = workspace_registry;
  opts.preset = preset;
  opts.plan_mode = plan_mode;
  opts.disable_progress_updates = cfg.progress_updates_disabled;
  opts.include_harness_identity = cfg.include_harness_identity;
  opts.include_runtime_context = cfg.include_runtime_context;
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
  // 创造模式会话内 dshn_plugin_dev 的安装/启停只改 PluginManager；退出前合并写回共享配置，
  // 否则 headless 进程结束后插件会回到旧 enabled 状态。
  auto persistPluginStates = [&]() {
    if (!with_tools) return;
    // 聊天期间桌面端可能改了窗口宽度 / 更新渠道 / 其他配置：不能拿启动时的整份快照写回覆盖它们。
    // 重新读盘，只把本进程的插件状态合并进去。
    auto fresh = cfg_store->load();
    if (!fresh) {
      std::cerr << "[WARN] Failed to reload config before persisting plugin states: " << fresh.error().message << '\n';
      return;
    }
    auto& current = fresh.value();
    // 只把本进程真正改过的插件状态合并进去（对比启动时快照），桌面端同期改的其它插件保留磁盘上的新值。
    const auto& startup_plugins = cfg_res.value().plugins;
    for (auto& [id, state] : plugin_mgr.exportSavedStates()) {
      const auto it = startup_plugins.find(id);
      const bool changed = it == startup_plugins.end() ||
                           it->second.installed != state.installed ||
                           it->second.enabled != state.enabled || it->second.config != state.config;
      if (changed) current.plugins[id] = std::move(state);
    }
    if (auto saved = cfg_store->save(current); !saved) {
      std::cerr << "[WARN] Failed to persist plugin states: " << saved.error().message << '\n';
    }
  };
  if (!prompt.empty() && prompt.front() == '/') {
    if (auto dispatched = slash_cmds->tryDispatch(prompt, loop->makeSessionRef()); dispatched.has_value()) {
      if (!*dispatched) {
        std::cerr << "[SlashError] " << dispatched->error().message << '\n';
        persistPluginStates();
        return 1;
      }
      if (dispatched->value().kind == dsh::agent::SlashCommandOutcome::Kind::HandledLocally) {
        std::cout << dispatched->value().message_or_prompt << '\n';
        persistPluginStates();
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
    persistPluginStates();
    return 1;
  }

  std::cout << "[Stats] status=ok elapsed_ms=" << elapsed_ms
            << " tool_calls=" << tool_calls
            << " events=" << loop->eventCount() << '\n';
  persistPluginStates();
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


}  // namespace dsh::cli
