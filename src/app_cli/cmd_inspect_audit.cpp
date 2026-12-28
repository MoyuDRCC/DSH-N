#include "app_cli/cli_commands.h"

#include "agent/agent_loop.h"
#include "agent/session_manager.h"
#include "agent/surface.h"
#include "agent/workspace/workspace_registry.h"
#include "base/event_bus.h"
#include "base/utf.h"
#include "compat/attachments.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "compat/paths.h"
#include "compat/session_store.h"
#include "compat/storage_json.h"
#include "exec/tools/builtin_tools.h"
#include "exec/world/local_world.h"
#include "llm/provider.h"
#include "net/http_transport.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <malloc.h>
#include <windows.h>
#include <psapi.h>
#endif

namespace dsh::cli {

namespace {

struct MemSample {
  size_t private_mb = 0;
  size_t working_set_mb = 0;
  size_t peak_working_set_mb = 0;
};

MemSample sampleProcessMemory() {
  MemSample m{};
#ifdef _WIN32
  PROCESS_MEMORY_COUNTERS_EX pmc{};
  pmc.cb = sizeof(pmc);
  if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
    m.private_mb = pmc.PrivateUsage / (1024 * 1024);
    m.working_set_mb = pmc.WorkingSetSize / (1024 * 1024);
    m.peak_working_set_mb = pmc.PeakWorkingSetSize / (1024 * 1024);
  }
#endif
  return m;
}

}  // namespace

int cmdInspectHome(int argc, char** argv) {
  std::optional<std::filesystem::path> override_home;
  if (argc >= 3) override_home = std::filesystem::path(dsh::utf::utf8ToWide(argv[2]));
  const auto home = dsh::compat::resolveDshHome(override_home);
  std::cout << "DSH_HOME: " << dsh::utf::wideToUtf8(home.wstring()) << '\n';

  dsh::compat::ConfigStore cfg_store(home);
  auto cfg_res = cfg_store.load();
  if (cfg_res) {
    const auto& cfg = cfg_res.value();
    size_t total_models = 0;
    for (const auto& p : cfg.custom_providers) total_models += p.models.size();
    std::cout << "Default route: provider=" << cfg.default_provider
              << " model=" << cfg.default_model
              << " effort=" << cfg.default_reasoning_effort
              << " permission=" << cfg.default_permission_mode << '\n';
    std::cout << "Custom providers (from cordis.patch.yml): " << cfg.custom_providers.size()
              << " (" << total_models << " models)\n";
    for (const auto& p : cfg.custom_providers) {
      std::cout << "  * " << p.provider_id
                << " [" << p.protocol << "] " << p.base_url
                << " (" << p.models.size() << " models)\n";
    }
    std::cout << "MCP servers configured: " << cfg.mcp_servers.size() << '\n';
    for (const auto& m : cfg.mcp_servers) {
      std::cout << "  * " << m.name << " [" << m.transport << "] "
                << (m.transport == "stdio" ? m.command : m.url)
                << (m.disabled ? " (disabled)" : "") << '\n';
    }
  } else {
    std::cout << "Config error: [" << cfg_res.error().code << "] " << cfg_res.error().message << '\n';
  }

  dsh::agent::WorkspaceRegistry ws_registry(home);
  auto snap = ws_registry.open();
  if (snap) {
    auto snapshot = ws_registry.snapshot();
    std::cout << "Workspaces: " << snapshot->workspaces.size()
              << " (initialized=" << (snapshot->initialized ? "true" : "false") << ")\n";
  } else {
    std::cout << "Workspaces error: [" << snap.error().code << "] " << snap.error().message << '\n';
  }

  dsh::compat::SessionStore ss(home / "sessions");
  auto list = ss.listSessions();
  if (list) {
    std::cout << "Sessions found: " << list.value().size() << '\n';
    size_t shown = 0;
    for (const auto& s : list.value()) {
      if (shown++ >= 5) break;
      dsh::compat::WorkspaceStore session_cache(home / "storages");
      auto cached_title = session_cache.readCachedSessionTitle(s.header.id);
      std::cout << "  - id=" << s.header.id
                << " v" << s.physical_version
                << " bytes=" << s.file_bytes
                << " title=\"" << cached_title.value_or("(untitled)") << "\""
                << " cwd=" << s.header.cwd.value_or("(none)") << '\n';
    }
  } else {
    std::cout << "Sessions error: [" << list.error().code << "] " << list.error().message << '\n';
  }

  dsh::compat::CredentialStore cs(home);
  auto refs = cs.listManagedRefs();
  if (refs) {
    std::cout << "Managed credential refs: " << refs.value().size() << " (values redacted)\n";
  }
  return 0;
}

int cmdListModels() {
  const auto home = dsh::compat::resolveDshHome();
  dsh::compat::ConfigStore cfg_store(home);
  auto cfg_res = cfg_store.load();
  if (!cfg_res) {
    std::cerr << "Config error: " << cfg_res.error().message << '\n';
    return 1;
  }
  const auto& cfg = cfg_res.value();
  auto creds = std::make_shared<dsh::compat::CredentialStore>(home);
  auto http = std::shared_ptr<dsh::net::IHttpTransport>(dsh::net::createDefaultHttpTransport());
  dsh::llm::ProviderRegistry reg(http, creds);
  reg.loadFromConfig(cfg);

  std::cout << "Default: " << cfg.default_provider << " / " << cfg.default_model
            << " (effort=" << cfg.default_reasoning_effort << ")\n\n";
  for (const auto& pi : reg.listProviders()) {
    std::cout << "[" << pi.id << "] " << pi.display_name << " (" << pi.protocol << ")\n";
    for (const auto& m : pi.models) {
      std::cout << "  - " << m.id << " (" << m.name
                << ", ctx=" << m.context_window
                << ", max_out=" << m.max_tokens << ")";
      if (!m.reasoning_efforts.empty()) {
        std::cout << " efforts=[";
        for (size_t i = 0; i < m.reasoning_efforts.size(); ++i) {
          if (i > 0) std::cout << ",";
          std::cout << m.reasoning_efforts[i].first;
        }
        std::cout << "]";
      }
      std::cout << '\n';
    }
  }
  return 0;
}

int cmdWriteCompatFixture(int argc, char** argv) {
  if (argc < 3) {
    std::cerr << "Usage: dsh_cli --write-compat-fixture <dsh_home_path>\n";
    return 2;
  }
  const std::filesystem::path home(dsh::utf::utf8ToWide(argv[2]));
  std::error_code ec;
  std::filesystem::remove_all(home, ec);
  std::filesystem::create_directories(home, ec);

  class FixtureProvider final : public dsh::llm::ILlmProvider {
  public:
    int step = 0;
    dsh::llm::ProviderInfo info() const override {
      dsh::compat::ModelDefinition m{"deepseek-v4-flash", "DeepSeek-V4-Flash", 128000, 8192, {}};
      return {"deepseek-official", "DeepSeek", "openai-completions", {m}, 128000};
    }
    dsh::Result<void> generateStream(const dsh::llm::GenerateRequest& req,
                                     const dsh::llm::ChunkCallback& cb,
                                     std::stop_token) override {
      if (req.on_attempt_started) req.on_attempt_started();
      ++step;
      if (step == 1) {
        cb({dsh::llm::StreamChunk::Kind::ReasoningDelta, 1790000000100LL, 0, "Inspecting CMakeLists.txt", "", "", std::nullopt, ""});
        cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 1790000000110LL, 1, "", "call_fix_1", "read", std::nullopt, ""});
        cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 1790000000120LL, 1, R"({"file_path":"CMakeLists.txt","limit":5})", "call_fix_1", "read", std::nullopt, ""});
        cb({dsh::llm::StreamChunk::Kind::Usage, 1790000000130LL, 0, "", "", "", dsh::llm::TokenUsage{500, 40, 0, 0, 12}, ""});
        cb({dsh::llm::StreamChunk::Kind::FinishReason, 1790000000140LL, 0, "", "", "", std::nullopt, "tool_calls"});
      } else {
        cb({dsh::llm::StreamChunk::Kind::TextDelta, 1790000000200LL, 0, "DSH-N bidirectional compatibility verified!", "", "", std::nullopt, ""});
        cb({dsh::llm::StreamChunk::Kind::Usage, 1790000000210LL, 0, "", "", "", dsh::llm::TokenUsage{120, 24, 480, 0, 0}, ""});
        cb({dsh::llm::StreamChunk::Kind::FinishReason, 1790000000220LL, 0, "", "", "", std::nullopt, "stop"});
      }
      return dsh::Result<void>::success();
    }
  };

  std::error_code cwd_ec;
  const std::filesystem::path work_dir = std::filesystem::current_path(cwd_ec);
  const std::string cwd_str = dsh::utf::wideToUtf8(work_dir.wstring());
  const std::string ws_title =
      work_dir.filename().empty() ? std::string("DSH-N") : dsh::utf::wideToUtf8(work_dir.filename().wstring());
  auto ws_registry = std::make_shared<dsh::agent::WorkspaceRegistry>(home);
  if (auto opened = ws_registry->open(); !opened) {
    std::cerr << "Workspace open failed: " << opened.error().message << '\n';
    return 1;
  }
  auto created_ws = ws_registry->create(cwd_str, ws_title);
  if (!created_ws) {
    std::cerr << "Workspace create failed: " << created_ws.error().message << '\n';
    return 1;
  }
  if (auto attached = ws_registry->attachSession(created_ws.value().id, "sess-from-dsh-n"); !attached) {
    std::cerr << "Workspace attach failed: " << attached.error().message << '\n';
    return 1;
  }

  auto ss = std::make_shared<dsh::compat::SessionStore>(home / "sessions");
  auto att = std::make_shared<dsh::compat::AttachmentStore>(home);
  auto bus = std::make_shared<dsh::EventBus>();
  auto creds = std::make_shared<dsh::compat::CredentialStore>(home);
  auto http = std::shared_ptr<dsh::net::IHttpTransport>(dsh::net::createDefaultHttpTransport());
  auto providers = std::make_shared<dsh::llm::ProviderRegistry>(http, creds);
  providers->registerProvider(std::make_shared<FixtureProvider>(), true);

  auto world = std::make_shared<dsh::exec::LocalWorld>(work_dir, dsh::agent::SandboxMode::ReadOnly);
  auto tools = std::make_shared<dsh::agent::ToolRegistry>();
  dsh::exec::registerBuiltinTools(*tools, world, http);

  dsh::compat::SessionHeader hdr;
  hdr.id = "sess-from-dsh-n";
  hdr.created_at_ms = 1790000000000LL;
  hdr.cwd = cwd_str;
  hdr.agent_preset = "standard";
  auto wh = ss->createSession(hdr);
  if (!wh) {
    std::cerr << "Create session failed: " << wh.error().message << '\n';
    return 1;
  }

  dsh::agent::AgentOptions opts;
  opts.selection = {"deepseek-official", "deepseek-v4-flash", "medium", 8192, std::nullopt};
  opts.workspace_root = cwd_str;
  opts.workspace_registry = ws_registry;
  dsh::agent::AgentLoop loop(std::move(wh.value()), {}, providers, tools, att, bus, opts);
  loop.enqueueMessage("读取 CMakeLists.txt 前五行并验证双向兼容");
  auto r = loop.runPendingTurns();
  if (!r) {
    std::cerr << "AgentLoop failed: " << r.error().message << '\n';
    return 1;
  }
  dsh::compat::WorkspaceStore session_cache(home / "storages");
  (void)session_cache.updateCachedSessionTitle("sess-from-dsh-n", "读取 CMakeLists.txt 前五行并验证双向兼容");
  std::cout << "Wrote DSH-N compat fixture to: " << dsh::utf::wideToUtf8(home.wstring())
            << " (" << loop.eventCount() << " events)\n";
  return 0;
}

int cmdAuditHistory(int argc, char** argv) {
  std::optional<std::filesystem::path> override_home;
  if (argc >= 3) override_home = std::filesystem::path(dsh::utf::utf8ToWide(argv[2]));
  const auto home = dsh::compat::resolveDshHome(override_home);

  const auto m0 = sampleProcessMemory();
  const auto t_scan0 = std::chrono::steady_clock::now();
  auto ss = std::make_shared<dsh::compat::SessionStore>(home / "sessions");
  auto list_res = ss->listSessions();
  const auto scan_ms = std::chrono::duration<double, std::milli>(
                           std::chrono::steady_clock::now() - t_scan0)
                           .count();
  const auto m_scan = sampleProcessMemory();

  if (!list_res) {
    std::cerr << "listSessions failed: [" << list_res.error().code << "] " << list_res.error().message << '\n';
    return 1;
  }

  auto summaries = std::move(list_res.value());
  std::cout << "=== 1. Header Scan (listSessions) ===\n"
            << "  sessions_discovered = " << summaries.size() << "\n"
            << "  scan_elapsed_ms     = " << scan_ms << "\n"
            << "  mem_before_mb       = priv:" << m0.private_mb << " ws:" << m0.working_set_mb << "\n"
            << "  mem_after_scan_mb   = priv:" << m_scan.private_mb << " ws:" << m_scan.working_set_mb << "\n\n";

  size_t ok_count = 0;
  size_t fail_count = 0;
  size_t torn_tail_count = 0;
  uint64_t total_events = 0;
  uint64_t total_zstd_bytes = 0;
  std::map<std::string, size_t> error_counts;
  std::vector<std::string> error_samples;

  const auto t_all0 = std::chrono::steady_clock::now();
  for (const auto& s : summaries) {
    total_zstd_bytes += s.file_bytes;
    auto loaded = ss->readSession(s.log_path);
    if (!loaded) {
      ++fail_count;
      const std::string key = loaded.error().code + ": " + loaded.error().message.substr(0, 80);
      error_counts[key]++;
      if (error_samples.size() < 12) {
        error_samples.push_back(s.header.id + " -> [" + loaded.error().code + "] " + loaded.error().message);
      }
      continue;
    }
    ++ok_count;
    if (loaded.value().had_torn_tail) ++torn_tail_count;
    total_events += loaded.value().events.size();
  }
  const auto all_ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - t_all0)
                          .count();
  const auto m_all = sampleProcessMemory();

  std::cout << "=== 2. Full Corpus Parse Audit (" << summaries.size() << " sessions, "
            << (total_zstd_bytes / (1024 * 1024)) << " MB compressed) ===\n"
            << "  ok_sessions         = " << ok_count << "\n"
            << "  failed_sessions     = " << fail_count << "\n"
            << "  torn_tail_recovered = " << torn_tail_count << "\n"
            << "  total_events_parsed = " << total_events << "\n"
            << "  corpus_elapsed_ms   = " << all_ms << "\n"
            << "  mem_after_corpus_mb = priv:" << m_all.private_mb
            << " ws:" << m_all.working_set_mb
            << " peak_ws:" << m_all.peak_working_set_mb << "\n";

  if (!error_counts.empty()) {
    std::cout << "  Error breakdown:\n";
    for (const auto& [k, cnt] : error_counts) {
      std::cout << "    * (" << cnt << "x) " << k << "\n";
    }
    std::cout << "  Sample failures:\n";
    for (const auto& s : error_samples) {
      std::cout << "    - " << s << "\n";
    }
  }
  std::cout << "\n";

  std::sort(summaries.begin(), summaries.end(), [](const auto& a, const auto& b) {
    return a.file_bytes > b.file_bytes;
  });

  auto creds = std::make_shared<dsh::compat::CredentialStore>(home);
  auto http = std::shared_ptr<dsh::net::IHttpTransport>(dsh::net::createDefaultHttpTransport());
  auto providers = std::make_shared<dsh::llm::ProviderRegistry>(http, creds);
  auto tools = std::make_shared<dsh::agent::ToolRegistry>();
  auto att = std::make_shared<dsh::compat::AttachmentStore>(home);
  auto bus = std::make_shared<dsh::EventBus>();
  dsh::agent::SessionManager mgr(ss, providers, tools, att, bus, 3);

  std::cout << "=== 3. Top-8 Largest Long-Conversation Stress Test (SessionManager Cold Read) ===\n";
  const size_t top_n = std::min<size_t>(8, summaries.size());
  for (size_t i = 0; i < top_n; ++i) {
    const auto& s = summaries[i];
    const auto t0 = std::chrono::steady_clock::now();
    size_t ev_cnt = 0;
    size_t node_cnt = 0;
    {
      auto res = mgr.openColdRead(s.log_path);
      if (!res) {
        std::cout << "  #" << (i + 1) << " id=" << s.header.id
                  << " size_kb=" << (s.file_bytes / 1024)
                  << " FAIL [" << res.error().code << "] " << res.error().message << "\n";
        continue;
      }
      auto nodes = dsh::agent::buildSurfaceNodes(res.value().events);
      ev_cnt = res.value().events.size();
      node_cnt = nodes.size();
    }
#ifdef _WIN32
    _heapmin();
#endif
    const auto dt_ms = std::chrono::duration<double, std::milli>(
                           std::chrono::steady_clock::now() - t0)
                           .count();
    const auto mm = sampleProcessMemory();
    std::cout << "  #" << (i + 1) << " id=" << s.header.id.substr(0, 20)
              << " zstd_kb=" << (s.file_bytes / 1024)
              << " events=" << ev_cnt
              << " surface_nodes=" << node_cnt
              << " load_ms=" << dt_ms
              << " priv_mb=" << mm.private_mb
              << " ws_mb=" << mm.working_set_mb
              << " peak_ws_mb=" << mm.peak_working_set_mb << "\n";
  }

  std::cout << "\n=== 4. Top-8 Streaming Scan Projection (Desktop UI Cold-View Path: scanSession) ===\n";
  for (size_t i = 0; i < top_n; ++i) {
    const auto& s = summaries[i];
    const auto t0 = std::chrono::steady_clock::now();
    size_t ev_cnt = 0;
    dsh::agent::SurfaceAccumulator acc(256);
    auto scanned = ss->scanSession(s.log_path, [&](dsh::compat::SessionEvent&& ev) {
      ++ev_cnt;
      acc.feed(ev, 16384);
      return true;
    });
    const auto dt_ms = std::chrono::duration<double, std::milli>(
                           std::chrono::steady_clock::now() - t0)
                           .count();
#ifdef _WIN32
    _heapmin();
#endif
    const auto mm = sampleProcessMemory();
    if (!scanned) {
      std::cout << "  #" << (i + 1) << " FAIL [" << scanned.error().code << "] " << scanned.error().message << "\n";
      continue;
    }
    std::cout << "  #" << (i + 1) << " id=" << s.header.id.substr(0, 20)
              << " zstd_kb=" << (s.file_bytes / 1024)
              << " events=" << ev_cnt
              << " active_surface=" << acc.nodes().size()
              << " scan_ms=" << dt_ms
              << " resident_priv_mb=" << mm.private_mb
              << " resident_ws_mb=" << mm.working_set_mb << "\n";
  }
  return 0;
}

int cmdInspectAccount(int argc, char** argv) {
  std::optional<std::filesystem::path> override_home;
  if (argc >= 3) override_home = std::filesystem::path(dsh::utf::utf8ToWide(argv[2]));
  const auto home = dsh::compat::resolveDshHome(override_home);
  std::cout << "DSH_HOME: " << dsh::utf::wideToUtf8(home.wstring()) << '\n';

  auto http = std::shared_ptr<dsh::net::IHttpTransport>(dsh::net::createDefaultHttpTransport().release());
  auto creds = std::make_shared<dsh::compat::CredentialStore>(home);
  dsh::account::DeepSeekAccountService acc(http, creds);

  auto snap = acc.snapshot();
  std::cout << "Signed in (local grant): " << (snap.signed_in ? "YES" : "NO") << '\n';
  if (!snap.signed_in) {
    return 0;
  }

  std::stop_source stop;
  acc.refreshDetails("zh-CN", stop.get_token());
  snap = acc.snapshot();

  if (snap.profile.has_value()) {
    std::cout << "Profile: id=" << snap.profile->id
              << " name=\"" << snap.profile->name << "\""
              << " contact=\"" << snap.profile->contact << "\""
              << " avatar_url=\"" << snap.profile->avatar_url << "\""
              << " cached_avatar=\"" << dsh::utf::wideToUtf8(snap.local_avatar_path.wstring()) << "\"\n";
  } else {
    std::cout << "Profile error: " << snap.profile_error << '\n';
  }

  if (snap.balance.has_value()) {
    std::cout << "Normal wallets (" << snap.balance->normal_wallets.size() << "):\n";
    for (const auto& w : snap.balance->normal_wallets) {
      std::cout << "  * " << w.currency << " "
                << dsh::account::DeepSeekAccountService::formatBalance(w.balance, w.currency)
                << " (raw=" << w.balance << ")\n";
    }
    std::cout << "Bonus wallets (" << snap.balance->bonus_wallets.size() << "):\n";
    for (const auto& w : snap.balance->bonus_wallets) {
      std::cout << "  * " << w.currency << " "
                << dsh::account::DeepSeekAccountService::formatBalance(w.balance, w.currency)
                << " (raw=" << w.balance << ")\n";
    }
  } else {
    std::cout << "Balance error: " << snap.balance_error << '\n';
  }
  return 0;
}

}  // namespace dsh::cli
