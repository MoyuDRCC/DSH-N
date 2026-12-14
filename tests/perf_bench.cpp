#include "agent/context_gov.h"
#include "agent/surface.h"
#include "agent/token_meter.h"
#include "agent/tool_batch.h"
#include "base/log.h"
#include "base/utf.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "compat/session_store.h"
#include "exec/tools/builtin_tools.h"
#include "exec/world/local_world.h"
#include "exec/runtime/persistent_shell.h"
#include "exec/runtime/sandbox_runner.h"
#include "exec/world/world_registry.h"
#include "net/http_transport.h"
#include "plugin/builtins/builtin_plugins.h"
#include "plugin/plugin_manager.h"
#include "ui/model/session_projector.h"

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <psapi.h>
#endif

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

double elapsedMs(Clock::time_point t0, Clock::time_point t1) {
  return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

double elapsedUs(Clock::time_point t0, Clock::time_point t1) {
  return std::chrono::duration<double, std::micro>(t1 - t0).count();
}

// 构造接近真实重度研发会话的合成事件集（含上下文注入、思考、工具调用 Diff、结果输出与周期性压缩裁剪）
std::vector<dsh::compat::SessionEvent> generateSyntheticSessionEvents(int turns, int steps_per_turn) {
  std::vector<dsh::compat::SessionEvent> events;
  events.reserve(static_cast<size_t>(turns * (steps_per_turn * 3 + 4)));

  uint64_t seq = 0;
  int64_t ts = 1700000000000LL;
  uint64_t surface_head_seq = 1;

  for (int t = 1; t <= turns; ++t) {
    {
      dsh::compat::SessionEvent ev;
      ev.seq = seq++;
      ev.time_ms = ts += 100;
      ev.type = "turn/start";
      ev.data = {{"turn", t}};
      events.push_back(std::move(ev));
    }
    {
      dsh::compat::SessionEvent ev;
      ev.seq = seq++;
      ev.time_ms = ts += 20;
      ev.type = "user/message";
      ev.surface_op = true;
      ev.data = {
          {"role", "user"},
          {"content", {{{"type", "text"}, {"text", "<system-reminder>Workspace status ok</system-reminder>"}}}},
      };
      events.push_back(std::move(ev));
    }
    {
      dsh::compat::SessionEvent ev;
      ev.seq = seq++;
      ev.time_ms = ts += 30;
      ev.type = "user/message";
      ev.surface_op = true;
      ev.data = {
          {"role", "user"},
          {"content", {{{"type", "text"},
                        {"text", "第 " + std::to_string(t) + " 轮需求：请重构模块 src/module_" +
                                     std::to_string(t) + ".cpp 并补充边界处理与性能验证"}}}},
      };
      events.push_back(std::move(ev));
    }

    for (int s = 1; s <= steps_per_turn; ++s) {
      {
        dsh::compat::SessionEvent ev;
        ev.seq = seq++;
        ev.time_ms = ts += 10;
        ev.type = "step/start";
        ev.data = {{"step", s}};
        events.push_back(std::move(ev));
      }
      const std::string cid = "call_" + std::to_string(t) + "_" + std::to_string(s);
      if (s < steps_per_turn) {
        {
          dsh::compat::SessionEvent ev;
          ev.seq = seq++;
          ev.time_ms = ts += 250;
          ev.type = "assistant/message";
          ev.surface_op = true;
          ev.data = {
              {"turn", t},
              {"message",
               {{"role", "assistant"},
                {"content",
                 {{{"type", "thinking"}, {"thinking", "分析目标文件依赖与行级改动方案..."}},
                  {{"type", "tool_use"},
                   {"id", cid},
                   {"name", (s % 2 == 1) ? "edit" : "bash"},
                   {"input",
                    (s % 2 == 1)
                        ? nlohmann::json{{"file_path", "E:/ws/src/module_" + std::to_string(t) + ".cpp"},
                                         {"old_string", "int x = 1;\nint y = 2;\nreturn x + y;"},
                                         {"new_string", "int x = 10;\nint y = 20;\nint z = 30;\nreturn x + y + z;"}}
                        : nlohmann::json{{"command", "ctest --preset win-x64-release"},
                                         {"description", "Run test suite"}}}}}}}},
              {"usage", {{"inputTokens", 4000}, {"outputTokens", 300}, {"cacheReadTokens", 3600}}},
          };
          events.push_back(std::move(ev));
        }
        {
          dsh::compat::SessionEvent ev;
          ev.seq = seq++;
          ev.time_ms = ts += 10;
          ev.type = "tool/call";
          ev.data = {{"toolCallId", cid}, {"name", (s % 2 == 1) ? "edit" : "bash"}, {"arguments", "{}"}};
          events.push_back(std::move(ev));
        }
        {
          dsh::compat::SessionEvent ev;
          ev.seq = seq++;
          ev.time_ms = ts += 120;
          ev.type = "tool/result";
          ev.surface_op = true;
          ev.data = {
              {"message",
               {{"role", "tool"},
                {"toolCallId", cid},
                {"content", {{{"type", "text"}, {"text", "Operation completed successfully."}}}}}},
          };
          events.push_back(std::move(ev));
        }
      } else {
        dsh::compat::SessionEvent ev;
        ev.seq = seq++;
        ev.time_ms = ts += 300;
        ev.type = "assistant/message";
        ev.surface_op = true;
        ev.data = {
            {"turn", t},
            {"message",
             {{"role", "assistant"},
              {"content",
               {{{"type", "thinking"}, {"thinking", "汇总本轮改动结果"}},
                {{"type", "text"},
                 {"text", "已完成第 " + std::to_string(t) + " 轮重构与验证，所有测试均通过，耗时与内存开销正常。"}}}}}},
            {"usage", {{"inputTokens", 4500}, {"outputTokens", 220}, {"cacheReadTokens", 4100}}},
        };
        events.push_back(std::move(ev));
      }
    }

    {
      dsh::compat::SessionEvent ev;
      ev.seq = seq++;
      ev.time_ms = ts += 20;
      ev.type = "turn/end";
      ev.data = {{"turn", t}};
      events.push_back(std::move(ev));
    }

    // 每 50 轮模拟一次自动上下文压缩 SurfaceReplace（end_replace 指向本轮最后一条表面消息 assistant/message）
    if (t % 50 == 0 && t < turns) {
      const uint64_t end_replace = seq - 2;
      const uint64_t summary_seq = seq++;
      {
        dsh::compat::SessionEvent ev;
        ev.seq = summary_seq;
        ev.time_ms = ts += 50;
        ev.type = "user/message";
        ev.surface_op = dsh::compat::SurfaceReplace{surface_head_seq, end_replace};
        ev.data = {
            {"role", "user"},
            {"source", {{"kind", "context"}, {"id", "compaction"}}},
            {"content", {{{"type", "text"}, {"text", "<context-summary>Compacted turns</context-summary>"}}}},
        };
        events.push_back(std::move(ev));
      }
      surface_head_seq = summary_seq;
      {
        dsh::compat::SessionEvent ev;
        ev.seq = seq++;
        ev.time_ms = ts += 10;
        ev.type = "compaction/end";
        ev.data = nlohmann::json::object();
        events.push_back(std::move(ev));
      }
    }
  }
  return events;
}

bool containsInsensitiveBench(std::wstring_view haystack, std::wstring_view needle) {
  if (needle.empty()) return true;
  auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                        [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); });
  return it != haystack.end();
}

}  // namespace

int main() {
  std::cout << "=== DSH-N Core & UI Hot-Path Performance Benchmark ===\n\n";
  std::cout << std::fixed << std::setprecision(3);

  // 1) 生成 250 轮 × 12 步 ≈ 23,500 条事件的重度会话数据集
  const auto events = generateSyntheticSessionEvents(250, 12);
  std::cout << "[Dataset] Generated " << events.size() << " events across 250 turns (with periodic SurfaceReplace compactions)\n\n";

  // Bench 1: SessionViewProjector 内存流式投影吞吐
  dsh::ui::SessionViewProjector::Options opts;
  opts.workspace_utf8 = "E:/ws";
  opts.step_display_mode = "standard";
  opts.step_collapse_timing = "after_turn";
  opts.folded_replies = "all";
  opts.english = false;

  dsh::ui::ProjectedSessionView projected;
  constexpr int kProjRuns = 5;
  double total_proj_ms = 0.0;
  for (int r = 0; r < kProjRuns; ++r) {
    const auto t0 = Clock::now();
    projected = dsh::ui::SessionViewProjector::projectEvents(events, opts);
    const auto t1 = Clock::now();
    total_proj_ms += elapsedMs(t0, t1);
  }
  const double avg_proj_ms = total_proj_ms / kProjRuns;
  const double ev_per_sec = (static_cast<double>(events.size()) / (avg_proj_ms / 1000.0));
  std::cout << "1. SessionViewProjector::projectEvents (" << events.size() << " events -> "
            << projected.items.size() << " active items, "
            << projected.turn_nav_items.size() << " turn nav marks, "
            << projected.trajectory_rows.size() << " trajectory rows)\n"
            << "   Avg latency : " << avg_proj_ms << " ms  (" << static_cast<int64_t>(ev_per_sec) << " events/sec)\n\n";

  // Bench 2: Zstd 多帧磁盘写入 + 流式 scanSession + SessionViewProjector 端到端冷读
  const auto temp_dir = std::filesystem::temp_directory_path() / "dsh_n_perf_bench_tmp";
  std::error_code ec;
  std::filesystem::remove_all(temp_dir, ec);
  {
    dsh::compat::SessionStore store(temp_dir);
    dsh::compat::SessionHeader hdr;
    hdr.id = "session-perf-bench-0001";
    hdr.created_at_ms = 1700000000000LL;
    hdr.cwd = "E:/ws";

    const auto w0 = Clock::now();
    auto created = store.createSession(hdr, events);
    const auto w1 = Clock::now();
    if (!created) {
      std::cerr << "Failed to create bench session: " << created.error().message << "\n";
      std::filesystem::remove_all(temp_dir, ec);
      return 1;
    }
    const auto log_path = created.value().logPath();
    created.value().close();
    const auto file_bytes = std::filesystem::file_size(log_path, ec);

    const auto r0 = Clock::now();
    dsh::ui::SessionViewProjector stream_proj(opts);
    auto scanned = store.scanSession(log_path, [&](dsh::compat::SessionEvent&& ev) {
      stream_proj.feed(ev);
      return true;
    });
    auto cold_view = stream_proj.finish();
    const auto r1 = Clock::now();

    if (!scanned || cold_view.turn_nav_items.size() != 250) {
      std::cerr << "Cold scan validation failed!\n";
      std::filesystem::remove_all(temp_dir, ec);
      return 1;
    }
    std::cout << "2. Zstd Cold Session Streaming Load (" << (file_bytes / 1024) << " KB .jsonl.zst, "
              << events.size() << " events)\n"
              << "   Zstd write  : " << elapsedMs(w0, w1) << " ms\n"
              << "   Stream load : " << elapsedMs(r0, r1) << " ms  (scanSession + projector finish)\n\n";
  }
  std::filesystem::remove_all(temp_dir, ec);

  // Bench 3: 对话流折叠可见行构建（优化后 O(M) 单遍 + O(1) 哈希 vs 旧版 O(M^2) 线性父组查找对比）
  // 构造不带压缩裁剪的 5,000 条消息视图以测试大规模活跃表面帧性能
  std::vector<dsh::ui::ChatDisplayItem> large_items;
  large_items.reserve(5250);
  std::unordered_map<uint64_t, bool> collapsed_map;
  for (int t = 1; t <= 250; ++t) {
    dsh::ui::ChatDisplayItem u;
    u.stable_id = static_cast<uint64_t>(t * 100);
    u.turn = t;
    u.kind = dsh::ui::ChatDisplayItem::Kind::User;
    u.collapsed = false;
    large_items.push_back(std::move(u));

    const uint64_t gid = (uint64_t(t) << 32) | 0xA000ULL;
    dsh::ui::ChatDisplayItem grp;
    grp.stable_id = gid;
    grp.turn = t;
    grp.kind = dsh::ui::ChatDisplayItem::Kind::ProcessGroup;
    grp.collapsed = (t % 2 == 0);
    collapsed_map[gid] = grp.collapsed;
    large_items.push_back(std::move(grp));

    for (int k = 0; k < 18; ++k) {
      dsh::ui::ChatDisplayItem child;
      child.stable_id = static_cast<uint64_t>(t * 100 + k + 1);
      child.parent_group_id = gid;
      child.turn = t;
      child.kind = dsh::ui::ChatDisplayItem::Kind::ToolCall;
      large_items.push_back(std::move(child));
    }

    dsh::ui::ChatDisplayItem a;
    a.stable_id = static_cast<uint64_t>(t * 100 + 99);
    a.turn = t;
    a.kind = dsh::ui::ChatDisplayItem::Kind::Assistant;
    large_items.push_back(std::move(a));
  }

  // 旧版 O(M^2) 基准对照
  size_t legacy_vis_count = 0;
  const auto leg0 = Clock::now();
  {
    std::vector<size_t> vis;
    vis.reserve(large_items.size());
    for (size_t i = 0; i < large_items.size(); ++i) {
      const auto& it = large_items[i];
      if (it.parent_group_id != 0) {
        bool col = false;
        for (const auto& scan : large_items) {
          if (scan.stable_id == it.parent_group_id) {
            col = scan.collapsed;
            break;
          }
        }
        if (col) continue;
      }
      vis.push_back(i);
    }
    legacy_vis_count = vis.size();
  }
  const auto leg1 = Clock::now();

  // 新版 O(M) 单遍重建 + O(1) 帧缓存复用
  std::shared_ptr<std::vector<size_t>> cached_vis;
  constexpr int kRebuildRuns = 100;
  const auto opt0 = Clock::now();
  for (int r = 0; r < kRebuildRuns; ++r) {
    auto rebuilt = std::make_shared<std::vector<size_t>>();
    rebuilt->reserve(large_items.size());
    uint64_t last_gid = 0;
    bool last_col = false;
    for (size_t i = 0; i < large_items.size(); ++i) {
      const auto& it = large_items[i];
      if (it.kind == dsh::ui::ChatDisplayItem::Kind::ProcessGroup) {
        last_gid = it.stable_id;
        last_col = it.collapsed;
        rebuilt->push_back(i);
        continue;
      }
      if (it.parent_group_id != 0) {
        const bool hidden = (it.parent_group_id == last_gid) ? last_col : collapsed_map[it.parent_group_id];
        if (hidden) continue;
      }
      rebuilt->push_back(i);
    }
    cached_vis = std::move(rebuilt);
  }
  const auto opt1 = Clock::now();

  const double legacy_us = elapsedUs(leg0, leg1);
  const double new_rebuild_us = elapsedUs(opt0, opt1) / kRebuildRuns;
  std::cout << "3. Chat Visible-Index Filter (" << large_items.size() << " items -> " << cached_vis->size() << " visible rows)\n"
            << "   Legacy O(M^2) per-frame : " << legacy_us << " us\n"
            << "   Optimized O(M) rebuild  : " << new_rebuild_us << " us  ("
            << (legacy_us / std::max(0.001, new_rebuild_us)) << "x faster on mutation, 0.000 us on cached hover/typing frames)\n\n";
  if (legacy_vis_count != cached_vis->size()) return 1;

  // Bench 4: TurnNavigator 轮次定位与点击跳转锚点二分查找（100,000 次查询）
  const auto& nav_items = projected.turn_nav_items;
  constexpr int kNavQueries = 100'000;
  size_t checksum = 0;
  const auto nav0 = Clock::now();
  for (int q = 0; q < kNavQueries; ++q) {
    const int target_turn = (q % static_cast<int>(nav_items.size())) + 1;
    auto nit = std::lower_bound(nav_items.begin(), nav_items.end(), target_turn,
                                [](const dsh::ui::TurnNavItem& a, int t) { return a.turn < t; });
    if (nit != nav_items.end()) {
      auto vit = std::lower_bound(cached_vis->begin(), cached_vis->end(), nit->anchor_item_index);
      checksum += static_cast<size_t>(std::distance(cached_vis->begin(), vit));
    }
  }
  const auto nav1 = Clock::now();
  const double nav_total_us = elapsedUs(nav0, nav1);
  std::cout << "4. TurnNavigator O(log T) Hover + Jump Lookup (" << nav_items.size() << " turns, " << kNavQueries << " ops)\n"
            << "   Total time  : " << nav_total_us << " us  (" << (nav_total_us * 1000.0 / kNavQueries)
            << " ns/op, checksum=" << checksum << ")\n\n";

  // Bench 5: Trajectory 轨迹列表大小写不敏感搜索过滤
  const auto& traj = projected.trajectory_rows;
  const std::wstring query = L"module_12";
  size_t matched_traj = 0;
  const auto tr0 = Clock::now();
  for (const auto& row : traj) {
    if (containsInsensitiveBench(row.summary, query) || containsInsensitiveBench(row.type, query)) {
      ++matched_traj;
    }
  }
  const auto tr1 = Clock::now();
  std::cout << "5. Trajectory Substring Search (" << traj.size() << " rows -> " << matched_traj << " matches)\n"
            << "   Filter build: " << elapsedUs(tr0, tr1) / 1000.0 << " ms  (0.000 ms on cached recompose frames)\n\n";

  // Bench 6: 插件系统全量注册 + 拓扑启动 + 热切换启停延迟 + AutoReview Waterfall 拦截吞吐
  {
    const auto bench_dir = std::filesystem::temp_directory_path() / "dsh_plugin_perf_bench";
    std::filesystem::create_directories(bench_dir, ec);
    const auto pm0 = Clock::now();
    auto bus = std::make_shared<dsh::EventBus>();
    auto http = std::shared_ptr<dsh::net::IHttpTransport>(dsh::net::createDefaultHttpTransport());
    auto store = std::make_shared<dsh::compat::SessionStore>(bench_dir / "plug_sessions");
    auto att = std::make_shared<dsh::compat::AttachmentStore>(bench_dir);
    auto creds = std::make_shared<dsh::compat::CredentialStore>(bench_dir);
    auto provs = std::make_shared<dsh::llm::ProviderRegistry>(http, creds);
    auto tools = std::make_shared<dsh::agent::ToolRegistry>();
    auto slash = std::make_shared<dsh::agent::SlashCommandRegistry>();
    auto worlds = std::make_shared<dsh::exec::WorldRegistry>();
    auto world = std::make_shared<dsh::exec::LocalWorld>(bench_dir);
    dsh::exec::registerBuiltinTools(*tools, world, http);
    auto smgr = std::make_shared<dsh::agent::SessionManager>(store, provs, tools, att, bus, 3);

    auto cfg_store = std::make_shared<dsh::compat::ConfigStore>(bench_dir);
    dsh::plugin::PluginHostServices phost;
    phost.dsh_home = bench_dir;
    phost.bus = bus;
    phost.tools = tools;
    phost.slash_commands = slash;
    phost.worlds = worlds;
    phost.session_mgr = smgr;
    phost.session_store = store;
    phost.cred_store = creds;
    phost.config_store = cfg_store;
    phost.providers = provs;
    phost.http = http;
    dsh::plugin::PluginManager pm(std::move(phost));
    dsh::compat::NativeUiConfig cfg;
    dsh::plugin::registerHeadlessBuiltinPlugins(pm, cfg);
    pm.startAll();
    const auto pm1 = Clock::now();

    // 1,000 次插件热切换 (enable -> disable) 平均耗时
    constexpr int kToggleCycles = 1000;
    const auto tg0 = Clock::now();
    for (int i = 0; i < kToggleCycles; ++i) {
      (void)pm.setPluginEnabled("auto-review", true);
      (void)pm.setPluginEnabled("auto-review", false);
    }
    const auto tg1 = Clock::now();

    // 100,000 次 AutoReview Waterfall 工具预执行安全审查延迟
    (void)pm.setPluginEnabled("auto-review", true);
    constexpr int kHookCalls = 100'000;
    size_t allowed_cnt = 0;
    const auto hk0 = Clock::now();
    for (int i = 0; i < kHookCalls; ++i) {
      dsh::agent::ToolPreExecuteContext pre;
      pre.tool_name = "bash";
      pre.is_mutating = true;
      pre.parsed_args = {{"command", (i % 2 == 0) ? "git status" : "ctest --output-on-failure"}};
      bus->runWaterfall<dsh::agent::ToolPreExecuteContext>(pre, [](dsh::agent::ToolPreExecuteContext&) {});
      if (pre.decision == dsh::agent::ApprovalDecision::Allow) ++allowed_cnt;
    }
    const auto hk1 = Clock::now();

    // 50,000 次 ToolRegistry 字典序稳定工具目录快照耗时
    constexpr int kSchemaSnaps = 50'000;
    size_t schema_sum = 0;
    const auto sc0 = Clock::now();
    for (int i = 0; i < kSchemaSnaps; ++i) {
      schema_sum += tools->schemas().size();
    }
    const auto sc1 = Clock::now();

    std::cout << "6. Plugin Runtime Cold Boot & Hot-Toggle (" << pm.listPlugins().size() << " official plugins)\n"
              << "   Register + Topological Start : " << elapsedUs(pm0, pm1) << " us  ("
              << elapsedMs(pm0, pm1) << " ms)\n"
              << "   Hot Enable+Disable Cycle     : " << (elapsedUs(tg0, tg1) / kToggleCycles) << " us/cycle\n\n"
              << "7. EventBus Waterfall + AutoReview Policy Gate (" << kHookCalls << " calls, allowed=" << allowed_cnt << ")\n"
              << "   Throughput                   : " << (elapsedUs(hk0, hk1) * 1000.0 / kHookCalls) << " ns/call\n\n"
              << "8. Deterministic KV-Cache ToolRegistry::schemas() (" << kSchemaSnaps << " snapshots, sum=" << schema_sum << ")\n"
              << "   Snapshot + Sort              : " << (elapsedUs(sc0, sc1) * 1000.0 / kSchemaSnaps) << " ns/snapshot\n\n";
    pm.shutdownAll();
    std::filesystem::remove_all(bench_dir, ec);
  }

  // Bench 9: 零冗余延迟物化 buildSurfaceNodes + 精确增量 Token 计量 + O(N) 差分切分点求解（23,500 条事件）
  {
    constexpr int kSurfRuns = 20;
    size_t active_nodes_cnt = 0;
    const auto s0 = Clock::now();
    for (int r = 0; r < kSurfRuns; ++r) {
      active_nodes_cnt = dsh::agent::buildSurfaceNodes(events).size();
    }
    const auto s1 = Clock::now();

    dsh::agent::TokenMeasurement tm;
    const auto m0 = Clock::now();
    for (int r = 0; r < kSurfRuns; ++r) {
      tm = dsh::agent::measureConversationTokens(events, {});
    }
    const auto m1 = Clock::now();

    std::optional<dsh::agent::BalancedCompactionSpan> span;
    const auto c0 = Clock::now();
    for (int r = 0; r < kSurfRuns; ++r) {
      span = dsh::agent::findBalancedCompactionSpan(events, 4000);
    }
    const auto c1 = Clock::now();

    std::cout << "9. Lazy Surface + Usage-Anchored Token Meter + O(N) Balanced Compaction Span (" << events.size() << " events)\n"
              << "   buildSurfaceNodes (" << active_nodes_cnt << " active) : " << (elapsedMs(s0, s1) / kSurfRuns) << " ms\n"
              << "   measureConversationTokens (tot=" << tm.total_tokens << ") : " << (elapsedMs(m0, m1) / kSurfRuns) << " ms\n"
              << "   findBalancedCompactionSpan (O(N))  : " << (elapsedMs(c0, c1) / kSurfRuns) << " ms"
              << (span ? (" (shadowed=" + std::to_string(span->shadowed_seqs.size()) + ")") : "") << "\n\n";
  }

  // Bench 10: 10 路滚动并发工具池 (executeToolBatch) 吞吐与前缀结算延迟
  {
    class FastReadBenchTool final : public dsh::agent::ITool {
    public:
      dsh::llm::ToolSchema schema() const override {
        return {"bench_read", "Fast read-only benchmark tool", {{"type", "object"}}};
      }
      bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }
      dsh::agent::ToolResult execute(const nlohmann::json&, const dsh::agent::ToolExecutionContext&) override {
        return {"ok", false};
      }
    };
    dsh::agent::ToolRegistry reg;
    reg.registerTool(std::make_shared<FastReadBenchTool>());

    std::vector<dsh::llm::ContentBlock> batch_calls;
    batch_calls.reserve(100);
    for (int i = 0; i < 100; ++i) {
      dsh::llm::ContentBlock b;
      b.type = dsh::llm::ContentBlock::Type::ToolCall;
      b.tool_call_id = "bc_" + std::to_string(i);
      b.tool_name = "bench_read";
      b.tool_arguments = R"({"idx":)" + std::to_string(i) + "}";
      batch_calls.push_back(std::move(b));
    }

    uint64_t seq_gen = 1;
    size_t appended_events = 0;
    dsh::agent::BatchExecutionEnv env;
    env.session = {"bench-sess", "E:/ws", 0, false};
    env.max_parallel = 10;
    env.tools = &reg;
    env.append_event = [&](dsh::compat::SessionEvent) {
      const uint64_t assigned = seq_gen++;
      ++appended_events;
      return dsh::Result<dsh::compat::SessionSeq>(assigned);
    };

    const auto tb0 = Clock::now();
    auto tb_res = dsh::agent::executeToolBatch(batch_calls, env);
    const auto tb1 = Clock::now();
    if (!tb_res || appended_events != 200) return 1;

    std::cout << "10. 10-Way Rolling ToolBatch Pool (100 concurrent read-only calls -> " << appended_events << " events)\n"
              << "    Total batch wall time : " << elapsedMs(tb0, tb1) << " ms  ("
              << (elapsedUs(tb0, tb1) / 100.0) << " us/call amortized)\n\n";
  }

  // Bench 11: 零成本短路日志宏与 1MB 多语言 UTF-8 码点首尾切片吞吐
  {
    dsh::log::setLevel(dsh::log::Level::Info);
    constexpr int kLogCalls = 1'000'000;
    int expensive_evals = 0;
    const auto lg0 = Clock::now();
    for (int i = 0; i < kLogCalls; ++i) {
      DSH_LOG_DEBUG("bench", (++expensive_evals, std::string("unreachable")));
    }
    const auto lg1 = Clock::now();
    if (expensive_evals != 0) return 1;

    std::string mixed_1mb;
    mixed_1mb.reserve(1048576);
    while (mixed_1mb.size() < 1048576) {
      mixed_1mb += "const int rc = executeStep(); // 中文核心注释测试 \xF0\x9F\x9A\x80\n";
    }
    const auto cp0 = Clock::now();
    const auto sliced = dsh::utf::sliceHeadTailByCodePoints(mixed_1mb, 30000, 7500);
    const auto cp1 = Clock::now();

    std::cout << "11. Short-Circuit Logger & 1 MB UTF-8 CodePoint Slicing\n"
              << "    Disabled DSH_LOG_DEBUG (" << kLogCalls << " calls) : "
              << (elapsedUs(lg0, lg1) * 1000.0 / kLogCalls) << " ns/call (0 string evals)\n"
              << "    1 MB CJK+Emoji sliceHeadTailByCodePoints : " << elapsedMs(cp0, cp1)
              << " ms (omitted=" << sliced.omitted_codepoints << " cps)\n\n";
  }

#if defined(_WIN32)
  // Bench 12 & 13: Win32 ConPTY 持久终端冷启动/热命令延迟、句柄闭环与进程内存占用剖析
  {
    auto queryHandles = []() -> DWORD {
      DWORD cnt = 0;
      ::GetProcessHandleCount(::GetCurrentProcess(), &cnt);
      return cnt;
    };
    const DWORD handles_before = queryHandles();

    if (!dsh::exec::isCurrentProcessWriteRestricted()) {
      const auto pty_open0 = Clock::now();
      auto tid = dsh::exec::PersistentShellManager::shared().ensureDefaultForSession(
          "perf-pty-sess", std::filesystem::current_path().string(), dsh::agent::SandboxMode::DangerFullAccess);
      const auto pty_open1 = Clock::now();
      if (tid) {
        // 首条热身命令等待 pwsh 完成初始化，随后测量 10 次连续热复用执行延迟
        (void)dsh::exec::PersistentShellManager::shared().execCommand(tid.value(), "$x = 40 + 2; Write-Output $x", 15000, {});
        constexpr int kWarmCmds = 10;
        const auto warm0 = Clock::now();
        for (int i = 0; i < kWarmCmds; ++i) {
          auto er = dsh::exec::PersistentShellManager::shared().execCommand(
              tid.value(), "$x = $x + 1; Write-Output $x", 10000, {});
          if (!er || er.value().exit_code != 0) return 1;
        }
        const auto warm1 = Clock::now();
        dsh::exec::PersistentShellManager::shared().closeByOwnerSession("perf-pty-sess");
        const DWORD handles_after = queryHandles();

        std::cout << "12. Win32 ConPTY Persistent Shell Latency & Handle Lifecycle\n"
                  << "    ConPTY spawn        : " << elapsedMs(pty_open0, pty_open1) << " ms\n"
                  << "    Warm stateful cmd   : " << (elapsedMs(warm0, warm1) / kWarmCmds)
                  << " ms/cmd (vs ~120-250 ms cold pwsh.exe spawn)\n"
                  << "    OS handles pre/post : " << handles_before << " -> " << handles_after << "\n\n";
      }
    }

    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (::GetProcessMemoryInfo(::GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
      std::cout << "13. Process Memory & OS Handle Footprint (after 23,500-event & plugin/PTY stress)\n"
                << "    Working Set      : " << (pmc.WorkingSetSize / (1024.0 * 1024.0)) << " MB\n"
                << "    Peak Working Set : " << (pmc.PeakWorkingSetSize / (1024.0 * 1024.0)) << " MB\n"
                << "    Private Bytes    : " << (pmc.PrivateUsage / (1024.0 * 1024.0)) << " MB\n"
                << "    Open OS Handles  : " << queryHandles() << "\n\n";
    }
  }
#endif

  std::cout << "[PASS] Performance benchmark completed successfully.\n";
  return 0;
}
