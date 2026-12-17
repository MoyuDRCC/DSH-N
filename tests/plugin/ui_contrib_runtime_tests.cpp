#include "common/test_harness.h"

#include "agent/tool.h"
#include "base/event_bus.h"
#include "base/thread_pool.h"
#include "plugin/script_plugin_runtime.h"
#include "plugin/services/ui_contribution_store.h"

#include <nlohmann/json.hpp>

#include <string>

namespace {

using namespace dsh;
using namespace dsh::plugin;
using dsh::test::ScopedTempDir;

// 1) UiContributionStore 畸形 JSON 类型抗崩溃、workspaceMarks 原子标志与插件移除同步清理
void testUiContributionStoreTypeSafetyAndWorkspaceMarks() {
  UiContributionStore store;
  DSH_CHECK(!store.hasAnyWorkspaceMarks());

  // 故意传入全字段错类型载荷：严禁抛出 nlohmann::json::type_error
  const nlohmann::json malformed = {
      {"sidebarGroups", nlohmann::json::array({{
          {"modeId", "m1"},
          {"supportsDrill", "yes"},
          {"supportsNestedTree", 123},
          {"supportsCreate", nullptr},
          {"supportsReorder", nlohmann::json::array()},
          {"supportsAssign", nlohmann::json::object()},
          {"rev", -7},
          {"ackedActionSeq", "nan"},
          {"groups", nlohmann::json::array({{
              {"id", "g1"},
              {"label", "Group 1"},
              {"pinned", "true"},
              {"deletable", 0},
              {"renamable", nullptr},
              {"draggable", "nope"},
          }})},
      }})},
      {"menus", nlohmann::json::array({{
          {"id", "act1"},
          {"slot", "workspace.context"},
          {"order", "first"},
          {"divided", "yes"},
          {"danger", 1},
          {"checked", nullptr},
          {"disabled", nlohmann::json::array()},
      }})},
      {"headerBar", {
          {"clear", "false"},
          {"priority", "top"},
          {"items", nlohmann::json::array({{
              {"id", "h1"},
              {"title", "Tab 1"},
              {"running", "yes"},
              {"active", 1},
              {"closable", nullptr},
          }})},
      }},
      {"cornerOverlays", nlohmann::json::array({{
          {"id", "ov1"},
          {"title", "Overlay"},
          {"collapsed", "yes"},
      }})},
      {"actions", nlohmann::json::array({{
          {"id", "a1"},
          {"slot", "composer"},
          {"active", "1"},
          {"disabled", 0},
      }})},
      {"workspaceHeaderActions", nlohmann::json::array({{
          {"id", "wh1"},
          {"labelEn", "Remote"},
          {"order", 10},
          {"disabled", "false"},
      }})},
      {"workspaceMarks", {
          {"ws-1", {{"badge", "SSH"}, {"icon", "server"}, {"color", "#3B82F6"}, {"tooltipEn", "Remote Host"}}},
      }},
  };

  store.applyContributionPayload("ext.malformed", malformed);
  DSH_CHECK(store.hasAnyWorkspaceMarks());
  const auto modes = store.listSidebarGroupModes();
  DSH_CHECK(modes.size() == 1 && modes[0].rev == 0 && modes[0].supports_drill == true);
  const auto marks = store.workspaceMarksFor("ws-1", "");
  DSH_CHECK(marks.size() == 1 && marks[0].badge == "SSH" && marks[0].color == "#3B82F6");
  const auto wh = store.listWorkspaceHeaderActions();
  DSH_CHECK(wh.size() == 1 && wh[0].id == "wh1");

  // 传 null 清空 workspaceMarks 后，无锁快速路径标志必须同步归零
  store.applyContributionPayload("ext.malformed", {{"workspaceMarks", nullptr}});
  DSH_CHECK(!store.hasAnyWorkspaceMarks());
  DSH_CHECK(store.workspaceMarksFor("ws-1", "").empty());

  // 再次写入标记后通过 removePlugin 卸载插件，标志与区头动作亦同步清空
  store.applyContributionPayload("ext.malformed", {
      {"workspaceMarks", {{"ws-2", {{"badge", "DEV"}}}}},
  });
  DSH_CHECK(store.hasAnyWorkspaceMarks());
  store.removePlugin("ext.malformed");
  DSH_CHECK(!store.hasAnyWorkspaceMarks());
  DSH_CHECK(store.listWorkspaceHeaderActions().empty());
}

// 2) ScriptPluginRuntime QuickJS C 边界异常安全：畸形工具定义与槽位载荷转化为 JS 异常，绝不跨 C 栈崩溃宿主
void testQuickJsBoundaryExceptionSafety() {
  ScopedTempDir dir("dsh_qjs_safe_");
  const auto entry = dir.writeText("index.js", R"JS(
let caughtBadToolName = false;
try {
  dsh.tools.add({ name: 123, description: "bad" }, () => ({ ok: true }));
} catch (e) {
  caughtBadToolName = true;
}

// 非法类型字段（description 为数字、readOnly 为字符串）不得抛 C++ json::type_error 穿透 QuickJS C 栈
dsh.tools.add({ name: "safe_echo", description: 42, readOnly: "yes" }, (args) => {
  return { echoed: args && args.v ? args.v : "ok", caughtBadToolName };
});

// 错类型槽位载荷 + 正常 workspaceMarks 应安全送达 UiContributionStore
dsh.slots.contribute({
  sidebarGroups: [{ modeId: "m", rev: "bad", supportsDrill: 99 }],
  workspaceMarks: { "ws-qjs": { badge: "QJS", icon: "puzzle" } },
});
dsh.host.toast("safe toast", "info");
dsh.host.emitUiEvent("test.topic", { k: 1 });
)JS");

  ThreadPool pool{2};
  auto bus = std::make_shared<EventBus>();
  auto tools = std::make_shared<agent::ToolRegistry>();
  auto services = std::make_shared<ServiceRegistry>();
  auto contrib = std::make_shared<UiContributionStore>();
  services->put<UiContributionStore>(contrib);

  ScriptPluginRuntime::LaunchSpec spec;
  spec.plugin_id = "ext.qjs-safe";
  spec.bundle_dir = dir.path;
  spec.data_dir = dir.path / "data";
  spec.dsh_home = dir.path;
  spec.entry_path = entry;
  spec.capabilities = {"ui_contributions", "tools", "notifications"};

  ScriptPluginRuntime::HostDeps deps;
  deps.bus = bus;
  deps.tools = tools;
  deps.services = services;
  deps.pool = &pool;

  auto rt = std::make_shared<ScriptPluginRuntime>(std::move(spec), std::move(deps));
  auto started = rt->start();
  DSH_CHECK(started.ok());
  if (started.ok()) {
    auto call_res = rt->callTool("safe_echo", {{"v", "ping"}}, {});
    DSH_CHECK(call_res.ok());
    if (call_res.ok()) {
      auto parsed = nlohmann::json::parse(call_res.value(), nullptr, false);
      DSH_CHECK(parsed.is_object() && parsed.value("echoed", std::string{}) == "ping");
      DSH_CHECK(parsed.value("caughtBadToolName", false) == true);
    }
    DSH_CHECK(contrib->hasAnyWorkspaceMarks());
    const auto marks = contrib->workspaceMarksFor("ws-qjs", "");
    DSH_CHECK(marks.size() == 1 && marks[0].badge == "QJS");
  }
  rt->shutdown();
}

}  // namespace

int main() {
  dsh::test::initConsoleUtf8();
  DSH_RUN_CASE("UiContributionStore malformed JSON & workspaceMarks atomic flag",
               testUiContributionStoreTypeSafetyAndWorkspaceMarks);
  DSH_RUN_CASE("QuickJS C-boundary exception safety (tools/slots/toast)",
               testQuickJsBoundaryExceptionSafety);
  return dsh::test::finishAndReturn("dsh_ui_contrib_runtime_tests");
}
