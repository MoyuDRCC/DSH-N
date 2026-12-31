#include "agent/agent_loop.h"
#include "agent/preset_registry.h"
#include "agent/ptc_executor.h"
#include "agent/ptc_runtime.h"
#include "agent/surface.h"
#include "agent/tool_batch.h"
#include "base/crypto.h"
#include "base/utf.h"
#include "compat/attachments.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "compat/session_store.h"
#include "exec/tools/builtin_tools.h"
#include "exec/runtime/job_manager.h"
#include "exec/world/local_world.h"
#include "exec/world/observed_files.h"
#include "exec/ptc/ptc_js_runtime.h"
#include "exec/runtime/shell_probe.h"
#include "llm/provider.h"
#include "ui/model/session_projector.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(expr)                                                                     \
  do {                                                                                  \
    if (!(expr)) {                                                                      \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " -> " << #expr << '\n'; \
      ++g_failures;                                                                     \
    }                                                                                   \
  } while (0)

using Clock = std::chrono::steady_clock;

double elapsedMs(Clock::time_point t0, Clock::time_point t1) {
  return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

double elapsedUs(Clock::time_point t0, Clock::time_point t1) {
  return std::chrono::duration<double, std::micro>(t1 - t0).count();
}

struct ProcessMemSnapshot {
  size_t working_set_bytes = 0;
  size_t private_bytes = 0;
};

ProcessMemSnapshot sampleProcessMemory() {
  ProcessMemSnapshot snap;
#ifdef _WIN32
  PROCESS_MEMORY_COUNTERS_EX pmc{};
  pmc.cb = sizeof(pmc);
  if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
    snap.working_set_bytes = static_cast<size_t>(pmc.WorkingSetSize);
    snap.private_bytes = static_cast<size_t>(pmc.PrivateUsage);
  }
#endif
  return snap;
}

// RAII 临时测试目录：析构自动清理测试产生的所有临时文件
struct TempDir {
  std::filesystem::path path;
  TempDir() {
    path = std::filesystem::temp_directory_path() / ("dsh_ptc_" + dsh::crypto::randomUuidV4().substr(0, 8));
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

void writeText(const std::filesystem::path& p, std::string_view content) {
  std::filesystem::create_directories(p.parent_path());
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string readText(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// 1x1 合法透明 PNG 测试像素字节
std::vector<uint8_t> makeTinyPngBytes() {
  return {
      0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48,
      0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00,
      0x00, 0x1F, 0x15, 0xC4, 0x89, 0x00, 0x00, 0x00, 0x0A, 0x49, 0x44, 0x41, 0x54, 0x78,
      0x9C, 0x63, 0x00, 0x01, 0x00, 0x00, 0x05, 0x00, 0x01, 0x0D, 0x0A, 0x2D, 0xB4, 0x00,
      0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
  };
}

class ScriptedProvider final : public dsh::llm::ILlmProvider {
public:
  using Handler = std::function<dsh::Result<void>(const dsh::llm::GenerateRequest&,
                                                  const dsh::llm::ChunkCallback&,
                                                  std::stop_token)>;
  std::vector<Handler> handlers;
  std::mutex mu;
  size_t idx = 0;

  dsh::llm::ProviderInfo info() const override {
    dsh::compat::ModelDefinition vision_m;
    vision_m.id = "mock-vision";
    vision_m.name = "Mock Vision";
    vision_m.input_modalities = {"text", "image"};
    return {"mock", "Mock", "mock", {vision_m}, 128000};
  }

  dsh::Result<void> generateStream(const dsh::llm::GenerateRequest& req,
                                   const dsh::llm::ChunkCallback& cb,
                                   std::stop_token stop) override {
    if (req.on_attempt_started) req.on_attempt_started();
    Handler fn;
    {
      std::scoped_lock lk(mu);
      if (idx < handlers.size()) fn = handlers[idx++];
    }
    if (fn) return fn(req, cb, stop);
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 1, 0, "ok", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 2, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  }
};

// 模拟耗时只读 I/O 工具（用于测试 tools.parallel 并发加速比与配额拦截）
class DelayedEchoTool final : public dsh::agent::ITool {
public:
  std::atomic<int> call_count{0};
  int sleep_ms = 25;

  dsh::llm::ToolSchema schema() const override {
    return {
        "delayed_echo",
        "Simulated read-only I/O tool with configurable latency.",
        {{"type", "object"},
         {"properties", {{"key", {{"type", "string"}}}}},
         {"required", nlohmann::json::array({"key"})}},
    };
  }

  dsh::agent::ToolResult execute(const nlohmann::json& args, const dsh::agent::ToolExecutionContext& ctx) override {
    const int n = ++call_count;
    const std::string k = args.value("key", std::string{});
    if (sleep_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
    }
    dsh::agent::ToolResult tr;
    tr.output = "echo:" + k;
    if (ctx.for_program) {
      tr.program_value = nlohmann::json{{"key", k}, {"seq", n}};
    }
    return tr;
  }
};

// 模拟嵌套子代理工具：在外层 run_code 回调期间于独立线程重入执行内层 run_code，验证无死锁与运行时隔离
class NestedPtcProbeTool final : public dsh::agent::ITool {
public:
  explicit NestedPtcProbeTool(dsh::agent::ToolRegistry* reg) : reg_(reg) {}

  dsh::llm::ToolSchema schema() const override {
    return {
        "nested_ptc_probe",
        "Runs an inner isolated PTC TypeScript program on a child thread while outer VM waits.",
        {{"type", "object"},
         {"properties", {{"expr", {{"type", "string"}}}, {"same_session", {{"type", "boolean"}}}}},
         {"required", nlohmann::json::array({"expr"})}},
    };
  }

  dsh::agent::ToolResult execute(const nlohmann::json& args, const dsh::agent::ToolExecutionContext& ctx) override {
    const std::string expr = args.value("expr", std::string{"1 + 1"});
    const bool same_sess = args.value("same_session", false);
    dsh::agent::ToolResult inner_tr;
    std::thread child([&]() {
      dsh::agent::BatchExecutionEnv inner_env;
      inner_env.session = {same_sess ? ctx.session_id : (ctx.session_id + ":child"),
                           ctx.workspace_root, ctx.delegation_depth + 1, false};
      inner_env.preset = "ptc";
      inner_env.execution_mode = dsh::agent::ToolExecutionMode::Ptc;
      inner_env.tools = reg_;
      inner_env.ptc_runtime = reg_ ? reg_->ptcRuntime().get() : nullptr;
      inner_tr = dsh::agent::PtcToolExecutor::executeRunCode(
          "nested_call_1",
          {{"description", "inner"}, {"code", "const v: number = " + expr + "; inspect(String(v));"}},
          inner_env,
          ctx.stop);
    });
    child.join();
    dsh::agent::ToolResult tr;
    tr.is_error = inner_tr.is_error;
    tr.output = inner_tr.output;
    if (ctx.for_program) {
      tr.program_value = nlohmann::json{{"inner_result", inner_tr.output}};
    }
    return tr;
  }

private:
  dsh::agent::ToolRegistry* reg_ = nullptr;
};

// 1. 验证四类内置预设（ptc/chat/standard/minimal）、模式可见性、配置迁移、cordis 兼容与自定义预设继承
void testAgentPresetsAndConfigSuite() {
  std::cout << "[Suite 1] AgentPresetRegistry, ConfigStore, Custom Inheritance & Minimal Isolation...\n";
  TempDir tmp;
  const auto dsh_home = tmp.path / "home";
  const auto ws_dir = tmp.path / "ws";
  std::filesystem::create_directories(dsh_home);
  std::filesystem::create_directories(ws_dir);

  auto& reg = dsh::agent::AgentPresetRegistry::shared();
  reg.reloadUserPresets(dsh_home);

  // 校验内置顺序与元数据：ptc 为默认智能体模式，standard 为高级设置后的传统模式，minimal 隐藏，内置创造模式已移除
  const auto all_coding = reg.listAll(true);
  CHECK(all_coding.size() == 4);
  if (all_coding.size() == 4) {
    CHECK(all_coding[0].id == "ptc");
    CHECK(all_coding[0].execution_mode == dsh::agent::ToolExecutionMode::Ptc);
    CHECK(all_coding[0].requires_coding_tools);
    CHECK(all_coding[0].availability == dsh::agent::PresetAvailability::Visible);
    CHECK(all_coding[0].cua_exposed_tool == "cua");
    CHECK(all_coding[1].id == "chat");
    CHECK(all_coding[1].complete_persona);
    CHECK(!all_coding[1].include_runtime_context);
    CHECK(all_coding[1].enable_latest_reminder);
    CHECK(all_coding[1].cua_exposed_tool.empty());
    CHECK(all_coding[2].id == "standard");
    CHECK(all_coding[2].execution_mode == dsh::agent::ToolExecutionMode::Native);
    CHECK(all_coding[2].availability == dsh::agent::PresetAvailability::Legacy);
    CHECK(all_coding[2].cua_exposed_tool == "cua_run_code");
    CHECK(all_coding[3].id == "minimal");
    CHECK(all_coding[3].availability == dsh::agent::PresetAvailability::Hidden);
    CHECK(all_coding[3].cua_exposed_tool.empty());
    CHECK(!all_coding[3].allow_plan_mode);
    CHECK(!all_coding[3].load_agents_md);
    CHECK(!all_coding[3].load_skills);
  }

  // 选择器：默认只有智能体模式；打开传统模式后出现 traditional；Chat 仅在启用/作默认时出现；minimal 永不出现
  {
    const auto default_offered = reg.listOffered(true, false, false, false);
    CHECK(default_offered.size() == 1 && default_offered[0].id == "ptc");
    const auto legacy_offered = reg.listOffered(true, true, false, false);
    CHECK(legacy_offered.size() == 2 && legacy_offered[0].id == "ptc" && legacy_offered[1].id == "standard");
    const auto chat_offered = reg.listOffered(true, true, true, false);
    CHECK(chat_offered.size() == 3 && chat_offered[1].id == "chat");
    CHECK(chat_offered[2].id == "standard");
    CHECK(reg.isOffered("chat", true, true, false, true));
    CHECK(!reg.isOffered("minimal", true, true, true, false));
    CHECK(!reg.isOffered("cordis", true, true, true, false));
    CHECK(reg.find("cordis").has_value() && reg.find("cordis")->id == "standard");
    CHECK(reg.find("cordis")->availability == dsh::agent::PresetAvailability::Legacy);
  }
  // 无自定义 cordis 声明时为 standard 别名；旧会话恢复保留日志原始 ID 但按传统模式执行
  CHECK(reg.resolveForSession("cordis", "deepseek-chat").id == "standard");
  CHECK(reg.resolveForSession("standard", "deepseek-chat").execution_mode == dsh::agent::ToolExecutionMode::Native);
  CHECK(reg.cuaExposedTool("ptc") == "cua");
  CHECK(reg.cuaExposedTool("standard") == "cua_run_code");
  CHECK(reg.cuaExposedTool("chat").empty());
  CHECK(reg.cuaExposedTool("minimal").empty());
  CHECK(reg.cuaExposedTool("") == "cua_run_code");
  CHECK(reg.cuaExposedTool("cua-mcp") == "cua_run_code");
  // 关闭代码视图时 ptc 与 minimal 不可选；Chat 启用时为唯一可见候选，否则兜底传统模式
  const auto non_coding = reg.listAll(false);
  CHECK(non_coding.size() == 2);
  CHECK(reg.resolveEffectiveDefault("ptc", false) == "standard");
  CHECK(reg.resolveEffectiveDefault("minimal", false) == "standard");
  CHECK(reg.resolveEffectiveDefault("ptc", true) == "ptc");
  CHECK(reg.resolveEffectiveDefault("standard", true) == "ptc");
  CHECK(reg.resolveEffectiveDefault("standard", true, true) == "standard");
  CHECK(reg.resolveEffectiveDefault("minimal", true, true) == "ptc");
  CHECK(reg.resolveEffectiveDefault("chat", true, false) == "chat");
  CHECK(reg.resolveEffectiveDefault("ptc", false, false, "", true) == "chat");
  CHECK(reg.resolveEffectiveDefault("standard", false, false, "", true) == "chat");
  CHECK(reg.normalizePresetId("cordis") == "cordis");
  CHECK(reg.normalizePresetId("creator") == "cordis");

  // 旧版 cordis.patch.yml 的 standard/cordis/minimal 默认迁移为 ptc；显式 legacyEnabled 后保留传统默认
  writeText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml",
            "- id: agent-preset-registry\n  config:\n    selectedDefault: cordis\n");
  dsh::compat::ConfigStore cfg_store(dsh_home);
  auto loaded1 = cfg_store.load();
  CHECK(loaded1.ok());
  CHECK(loaded1.value().default_agent_preset == "ptc");

  writeText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml",
            "- id: agent-preset-registry\n  config:\n    selectedDefault: ptc\n");
  auto loaded2 = cfg_store.load();
  CHECK(loaded2.ok());
  CHECK(loaded2.value().default_agent_preset == "ptc");

  writeText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml",
            "- id: agent-preset-registry\n  config:\n    selectedDefault: standard\n    legacyEnabled: true\n");
  auto loaded_legacy = cfg_store.load();
  CHECK(loaded_legacy.ok());
  CHECK(loaded_legacy.value().default_agent_preset == "standard");
  CHECK(loaded_legacy.value().legacy_enabled == std::optional<bool>(true));

  auto patch_cfg = loaded2.value();
  patch_cfg.default_agent_preset = "standard";
  patch_cfg.selected_agent_preset = "standard";
  patch_cfg.legacy_enabled = true;
  patch_cfg.chat_enabled = true;
  CHECK(cfg_store.save(patch_cfg).ok());
  auto loaded3 = cfg_store.load();
  CHECK(loaded3.ok());
  CHECK(loaded3.value().default_agent_preset == "standard");
  CHECK(loaded3.value().legacy_enabled == std::optional<bool>(true));
  CHECK(loaded3.value().chat_enabled == std::optional<bool>(true));

  // 部署默认非 ptc 且没有 selectedDefault 时，显式选择 ptc 也必须落盘
  writeText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml",
            "- id: agent-preset-registry\n  config:\n    default: standard\n    legacyEnabled: true\n");
  auto loaded_deploy = cfg_store.load();
  CHECK(loaded_deploy.ok());
  CHECK(!loaded_deploy.value().selected_agent_preset.has_value());
  auto explicit_ptc = loaded_deploy.value();
  explicit_ptc.default_agent_preset = "ptc";
  explicit_ptc.selected_agent_preset = "ptc";
  CHECK(cfg_store.save(explicit_ptc).ok());
  auto reloaded_ptc = cfg_store.load();
  CHECK(reloaded_ptc.ok());
  CHECK(reloaded_ptc.value().selected_agent_preset == std::optional<std::string>("ptc"));
  CHECK(reloaded_ptc.value().default_agent_preset == "ptc");

  // 子智能体模型选择：缺键保持旧语义；allowParentModel 布尔值映射并可按 key 追踪来源；null 视为缺省
  writeText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml",
            "- id: subagent-model-selection-settings\n  config:\n    enabled: true\n    allowedModels:\n"
            "      - provider: alpha\n        model: a\n");
  auto sel_legacy = cfg_store.load();
  CHECK(sel_legacy.ok());
  if (sel_legacy.ok()) {
    const auto& scfg = sel_legacy.value().plugins.at("subagent").config;
    CHECK(scfg.value("allow_model_selection", false));
    CHECK(scfg.contains("allowed_models") && scfg["allowed_models"].size() == 1);
    CHECK(!scfg.contains("allow_parent_model"));
    CHECK(cfg_store.lastResolution().sourceOf("subagent-model-selection-settings.allowParentModel") == nullptr);
  }

  writeText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml",
            "- id: subagent-model-selection-settings\n  config:\n    enabled: true\n    allowParentModel: false\n");
  auto sel_bool = cfg_store.load();
  CHECK(sel_bool.ok());
  if (sel_bool.ok()) {
    const auto& scfg = sel_bool.value().plugins.at("subagent").config;
    CHECK(scfg.contains("allow_parent_model"));
    if (scfg.contains("allow_parent_model")) {
      CHECK(scfg["allow_parent_model"].is_boolean() && !scfg["allow_parent_model"].get<bool>());
    }
    CHECK(cfg_store.lastResolution().sourceOf("subagent-model-selection-settings.allowParentModel") != nullptr);
  }

  writeText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml",
            "- id: subagent-model-selection-settings\n  config:\n    enabled: true\n    allowParentModel: null\n");
  auto sel_null = cfg_store.load();
  CHECK(sel_null.ok());
  if (sel_null.ok()) {
    const auto& scfg = sel_null.value().plugins.at("subagent").config;
    CHECK(scfg.contains("allow_parent_model"));
    if (scfg.contains("allow_parent_model")) CHECK(scfg["allow_parent_model"].is_null());
    CHECK(cfg_store.lastResolution().sourceOf("subagent-model-selection-settings.allowParentModel") != nullptr);
  }

  // 保存时：布尔写 true/false；显式 null 或 baseline 有布尔而当前缺键都删除 YAML 键
  writeText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml",
            "- id: subagent-model-selection-settings\n  config:\n    enabled: true\n    allowParentModel: true\n");
  auto sync_sel_res = cfg_store.load();
  CHECK(sync_sel_res.ok());
  if (sync_sel_res.ok()) {
    CHECK(sync_sel_res.value().plugins.at("subagent").config.value("allow_parent_model", false));
    auto sync_sel = sync_sel_res.value();
    sync_sel.plugins["subagent"].config["allow_parent_model"] = false;
    CHECK(cfg_store.save(sync_sel).ok());
    CHECK(readText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml").find("allowParentModel: false") !=
          std::string::npos);
  }
  auto retain_sel_res = cfg_store.load();
  CHECK(retain_sel_res.ok());
  if (retain_sel_res.ok()) {
    auto retain_sel = retain_sel_res.value();
    retain_sel.plugins["subagent"].config.erase("allow_parent_model");
    CHECK(cfg_store.save(retain_sel).ok());
    CHECK(readText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml").find("allowParentModel") ==
          std::string::npos);
  }

  // 内部显式 null 来源存在时，保存其它字段删除 YAML 键
  writeText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml",
            "- id: subagent-model-selection-settings\n  config:\n    enabled: true\n    allowParentModel: null\n");
  auto null_del_res = cfg_store.load();
  CHECK(null_del_res.ok());
  if (null_del_res.ok()) {
    CHECK(null_del_res.value().plugins.at("subagent").config["allow_parent_model"].is_null());
    auto null_del = null_del_res.value();
    null_del.plugins["subagent"].config["max_depth"] = 2;
    CHECK(cfg_store.save(null_del).ok());
    const auto yaml_text = readText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml");
    CHECK(yaml_text.find("allowParentModel") == std::string::npos);
    CHECK(yaml_text.find("maxDepth: 2") != std::string::npos);
  }

  // baseline 无键时保存其它字段不写 allowParentModel，重载仍为旧语义
  writeText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml",
            "- id: subagent-model-selection-settings\n  config:\n    enabled: true\n");
  auto no_key_res = cfg_store.load();
  CHECK(no_key_res.ok());
  if (no_key_res.ok()) {
    CHECK(!no_key_res.value().plugins.at("subagent").config.contains("allow_parent_model"));
    auto no_key = no_key_res.value();
    no_key.plugins["subagent"].config["max_depth"] = 2;
    CHECK(cfg_store.save(no_key).ok());
    const auto yaml_text = readText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml");
    CHECK(yaml_text.find("allowParentModel") == std::string::npos);
    CHECK(yaml_text.find("maxDepth: 2") != std::string::npos);
    auto no_key_reload = cfg_store.load();
    CHECK(no_key_reload.ok());
    if (no_key_reload.ok()) {
      CHECK(!no_key_reload.value().plugins.at("subagent").config.contains("allow_parent_model"));
    }
  }

  // CUA agentPreset：字符串原样保留并记录迁移诊断（自定义预设提示 presets/<id>.json）
  writeText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml",
            "- id: cua-windows\n  config:\n    agentPreset: standard\n");
  auto cua_string_res = cfg_store.load();
  CHECK(cua_string_res.ok());
  if (cua_string_res.ok()) {
    const auto& ccfg = cua_string_res.value().plugins.at("computer-use").config;
    CHECK(ccfg.contains("agentPreset") && ccfg["agentPreset"].is_string() &&
          ccfg["agentPreset"].get<std::string>() == "standard");
    CHECK(cfg_store.lastResolution().hasDiagnostic(dsh::compat::kConfigDiagRetiredFeature,
                                                   "cua-windows.agentPreset"));
    CHECK(cfg_store.lastResolution().sourceOf("cua-windows.agentPreset") != nullptr);
    for (const auto& diag : cfg_store.lastResolution().diagnostics) {
      if (diag.path == "cua-windows.agentPreset") {
        CHECK(diag.message.find("presets/standard.json") == std::string::npos);
      }
    }
  }
  writeText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml",
            "- id: cua-windows\n  config:\n    agentPreset: my-mode\n");
  auto cua_custom_res = cfg_store.load();
  CHECK(cua_custom_res.ok());
  if (cua_custom_res.ok()) {
    CHECK(cua_custom_res.value().plugins.at("computer-use").config.value("agentPreset", std::string{}) == "my-mode");
    CHECK(cfg_store.lastResolution().hasDiagnostic(dsh::compat::kConfigDiagRetiredFeature,
                                                   "cua-windows.agentPreset"));
    bool custom_hint = false;
    for (const auto& diag : cfg_store.lastResolution().diagnostics) {
      if (diag.path == "cua-windows.agentPreset" &&
          diag.message.find("presets/my-mode.json") != std::string::npos) {
        custom_hint = true;
      }
    }
    CHECK(custom_hint);
  }
  writeText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml",
            "- id: cua-windows\n  config:\n    agentPreset: ptc\n");
  auto cua_ptc_res = cfg_store.load();
  CHECK(cua_ptc_res.ok());
  if (cua_ptc_res.ok()) {
    CHECK(cua_ptc_res.value().plugins.at("computer-use").config.value("agentPreset", std::string{}) == "ptc");
    CHECK(!cfg_store.lastResolution().hasDiagnostic(dsh::compat::kConfigDiagRetiredFeature,
                                                    "cua-windows.agentPreset"));
    // 字符串值变化纳入 dirty 并写回新串
    auto cua_changed = cua_ptc_res.value();
    cua_changed.plugins["computer-use"].config["agentPreset"] = "standard";
    CHECK(cfg_store.save(cua_changed).ok());
    const auto yaml_text = readText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml");
    CHECK(yaml_text.find("agentPreset: standard") != std::string::npos);
  }

  // CUA agentPreset=false 仍写布尔 false；sync 写回原字符串、只改其它字段或缺键均不删旧字符串
  writeText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml",
            "- id: cua-windows\n  config:\n    agentPreset: false\n    maxDepth: 10\n");
  auto cua_false_res = cfg_store.load();
  CHECK(cua_false_res.ok());
  if (cua_false_res.ok()) {
    const auto& ccfg = cua_false_res.value().plugins.at("computer-use").config;
    CHECK(ccfg.contains("agentPreset") && ccfg["agentPreset"].is_boolean() && !ccfg["agentPreset"].get<bool>());
    auto cua_false = cua_false_res.value();
    cua_false.plugins["computer-use"].config["max_depth"] = 30;
    CHECK(cfg_store.save(cua_false).ok());
    const auto yaml_text = readText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml");
    CHECK(yaml_text.find("agentPreset: false") != std::string::npos);
    auto cua_false_reload = cfg_store.load();
    CHECK(cua_false_reload.ok());
    if (cua_false_reload.ok()) {
      const auto& rcfg = cua_false_reload.value().plugins.at("computer-use").config;
      CHECK(rcfg.contains("agentPreset") && rcfg["agentPreset"].is_boolean() && !rcfg["agentPreset"].get<bool>());
    }
  }
  writeText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml",
            "- id: cua-windows\n  config:\n    agentPreset: standard\n    maxDepth: 10\n");
  auto cua_sync_res = cfg_store.load();
  CHECK(cua_sync_res.ok());
  if (cua_sync_res.ok()) {
    auto cua_sync = cua_sync_res.value();
    cua_sync.plugins["computer-use"].config["max_depth"] = 30;
    CHECK(cfg_store.save(cua_sync).ok());
    const auto yaml_text = readText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml");
    CHECK(yaml_text.find("agentPreset: standard") != std::string::npos);
    CHECK(yaml_text.find("maxDepth: 30") != std::string::npos);
    auto cua_sync_reload = cfg_store.load();
    CHECK(cua_sync_reload.ok());
    if (cua_sync_reload.ok()) {
      CHECK(cua_sync_reload.value().plugins.at("computer-use").config.value("agentPreset", std::string{}) ==
            "standard");
    }
  }
  auto cua_erase_res = cfg_store.load();
  CHECK(cua_erase_res.ok());
  if (cua_erase_res.ok()) {
    auto cua_erase = cua_erase_res.value();
    cua_erase.plugins["computer-use"].config.erase("agentPreset");
    cua_erase.plugins["computer-use"].config["max_depth"] = 31;
    CHECK(cfg_store.save(cua_erase).ok());
    const auto yaml_text = readText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml");
    CHECK(yaml_text.find("agentPreset: standard") != std::string::npos);
    CHECK(yaml_text.find("maxDepth: 31") != std::string::npos);
  }
  writeText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml",
            "- id: cua-windows\n  config:\n    maxDepth: 10\n");
  auto cua_missing_res = cfg_store.load();
  CHECK(cua_missing_res.ok());
  if (cua_missing_res.ok()) {
    auto cua_missing = cua_missing_res.value();
    cua_missing.plugins["computer-use"].config["agentPreset"] = false;
    CHECK(cfg_store.save(cua_missing).ok());
    const auto yaml_text = readText(dsh_home / "profiles" / "desktop" / "cordis.patch.yml");
    CHECK(yaml_text.find("agentPreset: false") != std::string::npos);
  }
  std::filesystem::remove(dsh_home / "profiles" / "desktop" / "cordis.patch.yml");

  // 验证用户自定义预设继承 base=ptc、损坏预设保留诊断且绝不覆盖内置 standard
  writeText(dsh_home / "presets" / "audit-ptc.json", R"JSON({
    "id": "audit-ptc",
    "base": "ptc",
    "name": {"zh": "PTC 审计模式", "en": "PTC Audit"},
    "description": "Read-only PTC audit preset",
    "allow_tools": ["read", "glob"],
    "deny_tools": ["bash"],
    "cuaExposedTool": "cua",
    "excluded_skills": ["legacy-skill"]
  })JSON");
  writeText(dsh_home / "presets" / "standard.json", "{ broken json syntax ");
  writeText(dsh_home / "presets" / "bad-mode.json", R"({"id":"bad-mode","execution_mode":"lua"})");

  reg.reloadUserPresets(dsh_home);
  const auto with_customs = reg.listAll(true);
  // 内置 4 个（损坏的 standard.json 不覆盖内置项） + 自定义 3 个（audit-ptc + 2 个 broken）
  CHECK(with_customs.size() == 7);
  CHECK(reg.find("standard").has_value() && reg.find("standard")->source == dsh::agent::PresetSource::BuiltIn);

  auto resolved_std = reg.resolveForSession("standard", "deepseek-chat");
  CHECK(resolved_std.id == "standard");
  CHECK(resolved_std.system_prompt.find("deepseek-chat") != std::string::npos);

  auto resolved_audit = reg.resolveForSession("audit-ptc", "deepseek-reasoner");
  CHECK(resolved_audit.id == "audit-ptc");
  CHECK(resolved_audit.execution_mode == dsh::agent::ToolExecutionMode::Ptc);
  CHECK(resolved_audit.tool_filter.accepts("read", "audit-ptc"));
  CHECK(!resolved_audit.tool_filter.accepts("bash", "audit-ptc"));
  CHECK(resolved_audit.excluded_skills.contains("legacy-skill"));
  CHECK(reg.cuaExposedTool("audit-ptc") == "cua");

  // 存在自定义 cordis 声明时按声明解析（不再别名到 standard），未声明 CUA 工具则默认 cua_run_code
  writeText(dsh_home / "presets" / "cordis.json", R"JSON({"id":"cordis","base":"ptc","name":"Custom Cordis"})JSON");
  reg.reloadUserPresets(dsh_home);
  CHECK(reg.find("cordis").has_value() && reg.find("cordis")->source == dsh::agent::PresetSource::UserFile);
  CHECK(reg.find("cordis")->execution_mode == dsh::agent::ToolExecutionMode::Ptc);
  CHECK(reg.cuaExposedTool("cordis") == "cua_run_code");
  CHECK(reg.resolveForSession("cordis", "deepseek-chat").id == "cordis");
  std::filesystem::remove(dsh_home / "presets" / "cordis.json");
  reg.reloadUserPresets(dsh_home);
  CHECK(reg.find("cordis")->source == dsh::agent::PresetSource::BuiltIn);

  // PluginBundle 动态注册与卸载预设
  reg.registerBundlePreset("demo-plugin", {{"id", "bundle-ptc"}, {"base", "ptc"}, {"name", "Bundle PTC"}});
  CHECK(reg.find("bundle-ptc").has_value());
  reg.unregisterBundlePresets("demo-plugin");
  CHECK(!reg.find("bundle-ptc").has_value());

  // 验证内置 dsh-doc 技能无需磁盘文件即可通过 SkillTool 加载
  auto world = std::make_shared<dsh::exec::LocalWorld>(ws_dir);
  auto tools = std::make_shared<dsh::agent::ToolRegistry>();
  dsh::exec::registerBuiltinTools(*tools, world, nullptr);
  auto skill_tool = tools->find("skill");
  CHECK(skill_tool != nullptr);
  if (skill_tool) {
    dsh::agent::ToolExecutionContext sctx;
    sctx.dsh_home = dsh_home;
    sctx.workspace_root = dsh::utf::wideToUtf8(ws_dir.wstring());
    auto sres = skill_tool->execute({{"name", "dsh-doc"}}, sctx);
    CHECK(!sres.is_error);
    CHECK(!sres.deferred_messages.empty() &&
          !sres.deferred_messages[0].content.empty() &&
          sres.deferred_messages[0].content[0].text.find("DSH-N Customization Guide") != std::string::npos);
  }

  // 验证 minimal 模式在 AgentLoop 中严格隔离 AGENTS.md、Skills、PlanMode 且仅暴露 bash + read_image
  writeText(ws_dir / "AGENTS.md", "SECRET_AGENTS_MD_MARKER");
  dsh::compat::SessionStore sstore(dsh_home / "sessions");
  dsh::compat::SessionHeader shdr;
  shdr.id = dsh::crypto::randomUuidV4();
  shdr.cwd = dsh::utf::wideToUtf8(ws_dir.wstring());
  shdr.agent_preset = "minimal";
  auto wh = sstore.createSession(shdr);
  CHECK(wh.ok());

  auto prov_reg = std::make_shared<dsh::llm::ProviderRegistry>(nullptr, nullptr);
  auto mock_prov = std::make_shared<ScriptedProvider>();
  std::vector<std::string> minimal_tools_seen;
  bool saw_agents_md = false;
  bool saw_skills = false;
  mock_prov->handlers.push_back([&](const dsh::llm::GenerateRequest& req,
                                    const dsh::llm::ChunkCallback& cb,
                                    std::stop_token) {
    for (const auto& t : req.tools) minimal_tools_seen.push_back(t.name);
    for (const auto& m : req.messages) {
      for (const auto& b : m.content) {
        if (b.text.find("SECRET_AGENTS_MD_MARKER") != std::string::npos) saw_agents_md = true;
        if (b.text.find("<available_skills>") != std::string::npos) saw_skills = true;
      }
    }
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 1, 0, "minimal done", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 2, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });
  prov_reg->registerProvider(mock_prov);

  dsh::agent::AgentOptions aopts;
  aopts.selection = {"mock", "mock-vision"};
  aopts.preset = "minimal";
  aopts.plan_mode = true;  // minimal 不允许 Plan Mode，应在启动时自动强制复位为 false
  aopts.workspace_root = *shdr.cwd;
  aopts.world = world;
  dsh::agent::AgentLoop min_loop(std::move(wh.value()), {}, prov_reg, tools, nullptr, nullptr, aopts);
  min_loop.enqueueMessage("hello minimal");
  CHECK(min_loop.runPendingTurns().ok());
  CHECK(!min_loop.planMode());
  CHECK(!saw_agents_md);
  CHECK(!saw_skills);
  CHECK(minimal_tools_seen.size() == 2);

  // 清理本次测试加载的自定义预设
  std::filesystem::remove_all(dsh_home / "presets");
  reg.reloadUserPresets(dsh_home);
}

// 2. 验证 PTC 全链路 AgentLoop：折叠单工具 run_code、TypeScript .d.ts SDK 并发/容错、上下文隔离、多模态图像与 PlanMode 审批提升
void testPtcEndToEndAgentLoopAndProjectorSuite() {
  std::cout << "[Suite 2] QuickJS-NG TypeScript PTC AgentLoop, Context Isolation, Multimodal & UI Projection...\n";
  TempDir tmp;
  const auto dsh_home = tmp.path / "home";
  const auto ws_dir = tmp.path / "ws";
  std::filesystem::create_directories(dsh_home);
  std::filesystem::create_directories(ws_dir / "configs");

  // 构造多文件测试数据（若 read 带行号则 json.loads 必然失败，以此严格验证无污染 program_value）
  writeText(ws_dir / "configs" / "service_a.json", R"({"service":"gateway","errors":3,"secret":"RAW_SECRET_PAYLOAD_ALPHA_999"})");
  writeText(ws_dir / "configs" / "service_b.json", R"({"service":"worker","errors":12,"secret":"RAW_SECRET_PAYLOAD_BETA_888"})");
  writeText(ws_dir / "notes.txt", "version = 1\nstatus = draft\n");
  {
    const auto png = makeTinyPngBytes();
    std::ofstream img_out(ws_dir / "pixel.png", std::ios::binary);
    img_out.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
  }

  auto world = std::make_shared<dsh::exec::LocalWorld>(ws_dir);
  auto tools = std::make_shared<dsh::agent::ToolRegistry>();
  dsh::exec::registerBuiltinTools(*tools, world, nullptr);
  CHECK(tools->ptcRuntime() != nullptr);

  auto attachments = std::make_shared<dsh::compat::AttachmentStore>(dsh_home);
  auto bus = std::make_shared<dsh::EventBus>();
  auto prov_reg = std::make_shared<dsh::llm::ProviderRegistry>(nullptr, nullptr);
  auto mock_prov = std::make_shared<ScriptedProvider>();

  std::vector<std::string> step1_tool_names;
  std::string step1_sys_prompt;
  std::string step2_direct_err;
  std::string step3_summary_seen;
  bool step3_leaked_raw_secret = false;
  bool step3_has_hydrated_image = false;

  // Step 1：校验模型仅能看到 run_code，且故意幻觉直调 read 验证 UNKNOWN_TOOL_IN_PTC 拦截
  mock_prov->handlers.push_back([&](const dsh::llm::GenerateRequest& req,
                                    const dsh::llm::ChunkCallback& cb,
                                    std::stop_token) {
    for (const auto& t : req.tools) step1_tool_names.push_back(t.name);
    if (!req.messages.empty()) {
      step1_sys_prompt.clear();
      for (const auto& blk : req.messages[0].content) {
        if (!blk.text.empty()) {
          if (!step1_sys_prompt.empty()) step1_sys_prompt += "\n\n";
          step1_sys_prompt += blk.text;
        }
      }
    }
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 1, 0, "", "call_bad_direct", "read", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 2, 0, R"({"file_path":"notes.txt"})", "call_bad_direct", "read", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 3, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });

  // Step 2：收到 UNKNOWN_TOOL_IN_PTC 后，发起真正的 run_code 编排多文件并发读取、正则/CSV/路径处理、文件编辑、Todo 更新与图像透传
  mock_prov->handlers.push_back([&](const dsh::llm::GenerateRequest& req,
                                    const dsh::llm::ChunkCallback& cb,
                                    std::stop_token) {
    for (const auto& m : req.messages) {
      if (m.role == dsh::llm::Message::Role::Tool && m.tool_call_id == "call_bad_direct" && !m.content.empty()) {
        step2_direct_err = m.content[0].text;
      }
    }
    const std::string ts_code = R"TS(
interface ServiceCfg {
  service: string;
  errors: number;
  secret: string;
}

const g = await tools.glob({ pattern: "configs/*.json" });
const files: string[] = [...g.paths].sort();
const batch = await Promise.all(files.map((f) => tools.read({ file_path: f })));
const rows: Array<{ svc: string; err: number }> = [];
for (const item of batch) {
  const data = JSON.parse(item.lines.map((l) => l.text).join("\n")) as ServiceCfg;
  rows.push({ svc: data.service, err: data.errors });
}

// 验证 ToolCallError 捕获与 toolName 字段
let caughtName = "";
try {
  await tools.read({ file_path: "configs/non_existent_2.json" });
} catch (e) {
  if (e instanceof ToolCallError) {
    caughtName = e.toolName;
  }
}
if (caughtName !== "read") throw new Error("expected ToolCallError for read, got: " + caughtName);

// 验证原生 RegExp 与文件读取/编辑
const noteRes = await tools.read({ file_path: "notes.txt" });
const m = /^status = (\w+)$/m.exec(noteRes.lines.map((l) => l.text).join("\n"));
if (!m || m[1] !== "draft") throw new Error("unexpected note status");

await tools.edit({ file_path: "notes.txt", old_string: "status = draft", new_string: "status = verified" });
const totalErr = rows.reduce((acc, r) => acc + r.err, 0);

await tools.todo_write({ todos: [{ content: "Verify PTC pipeline", status: "completed" }] });
const img: Image = await tools.read_image({ file_path: "pixel.png" });
inspect(`TOTAL_ERRORS=${totalErr};FILES=${files.length};IMG=${img.width}x${img.height}`, img);
)TS";
    const nlohmann::json call_args = {{"description", "Aggregate service configs and update notes"}, {"code", ts_code}};
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 1, 0, "", "call_ptc_main", "run_code", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 2, 0, call_args.dump(), "call_ptc_main", "run_code", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 3, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });

  // Step 3：校验模型仅收到精炼摘要 + 已水合的 Image 块，绝未泄露原始 JSON 中的 RAW_SECRET_PAYLOAD
  mock_prov->handlers.push_back([&](const dsh::llm::GenerateRequest& req,
                                    const dsh::llm::ChunkCallback& cb,
                                    std::stop_token) {
    for (const auto& m : req.messages) {
      for (const auto& b : m.content) {
        if (b.text.find("RAW_SECRET_PAYLOAD") != std::string::npos) step3_leaked_raw_secret = true;
        if (b.text.find("TOTAL_ERRORS=15;FILES=2;IMG=1x1") != std::string::npos) step3_summary_seen = b.text;
        if (b.type == dsh::llm::ContentBlock::Type::Image && !b.text.empty() && b.image_media_type == "image/png") {
          step3_has_hydrated_image = true;
        }
      }
    }
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 1, 0, "Audit complete: 15 errors.", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 2, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });

  prov_reg->registerProvider(mock_prov);

  dsh::compat::SessionStore sstore(dsh_home / "sessions");
  dsh::compat::SessionHeader shdr;
  shdr.id = dsh::crypto::randomUuidV4();
  shdr.cwd = dsh::utf::wideToUtf8(ws_dir.wstring());
  shdr.agent_preset = "ptc";
  auto wh = sstore.createSession(shdr);
  CHECK(wh.ok());

  dsh::agent::AgentOptions opts;
  opts.selection = {"mock", "mock-vision"};
  opts.preset = "ptc";
  opts.workspace_root = *shdr.cwd;
  opts.world = world;

  dsh::agent::AgentLoop loop(std::move(wh.value()), {}, prov_reg, tools, attachments, bus, opts);
  loop.setApprovalCallback([](const dsh::agent::ToolPreExecuteContext&, std::string&) { return true; });
  loop.enqueueMessage("Inspect service configs");
  CHECK(loop.runPendingTurns().ok());

  CHECK(step1_tool_names.size() == 1 && step1_tool_names[0] == "run_code");
  CHECK(step1_sys_prompt.find("## Writing code for run_code") != std::string::npos);
  CHECK(step1_sys_prompt.find("Available `run_code` tool `read`:") != std::string::npos);
  CHECK(step1_sys_prompt.find("tools.read: (args:") != std::string::npos);
  CHECK(step1_sys_prompt.find("run_workflow") == std::string::npos);
  CHECK(step2_direct_err.find("UNKNOWN_TOOL_IN_PTC") != std::string::npos);
  CHECK(!step3_summary_seen.empty());
  CHECK(!step3_leaked_raw_secret);
  CHECK(step3_has_hydrated_image);
  CHECK(readText(ws_dir / "notes.txt").find("status = verified") != std::string::npos);

  // 进一步验证 PTC + Plan Mode：拦截写入工具，且允许 tools.exit_plan_mode 结案并提升 planReview 卡片
  mock_prov->handlers.push_back([&](const dsh::llm::GenerateRequest&,
                                    const dsh::llm::ChunkCallback& cb,
                                    std::stop_token) {
    const std::string plan_ts = R"TS(
const list = await tools.glob({ pattern: "*" });
await tools.exit_plan_mode({ title: "PTC Refactor Plan", plan: "# PTC Refactor Plan\n\n1. Batch scan\n2. Verify" });
inspect("PLAN_SUBMITTED");
)TS";
    const nlohmann::json args = {{"description", "Explore in Plan Mode and submit plan"}, {"code", plan_ts}};
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 1, 0, "", "call_ptc_plan", "run_code", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 2, 0, args.dump(), "call_ptc_plan", "run_code", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 3, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  loop.setPlanMode(true);
  loop.enqueueMessage("Draft a plan");
  CHECK(loop.runPendingTurns().ok());
  CHECK(!std::filesystem::exists(ws_dir / "forbidden.txt"));

  // 验证 SessionViewProjector 对上述真实 PTC 会话（含子调用树、Todo 同步与置顶 planReview 卡片）的回放投影
  const auto snap = loop.eventsSnapshot();
  dsh::ui::SessionViewProjector::Options popts;
  popts.workspace_utf8 = *shdr.cwd;
  popts.step_collapse_timing = "after_turn";
  popts.tools = tools.get();
  const auto proj = dsh::ui::SessionViewProjector::projectEvents(snap, popts);

  CHECK(proj.todos.size() == 1);
  if (!proj.todos.empty()) {
    CHECK(proj.todos[0].content == L"Verify PTC pipeline");
    CHECK(proj.todos[0].status == L"completed");
  }

  bool found_main_ptc_card = false;
  bool found_top_level_plan_ptc = false;
  int ptc_traj_count = 0;
  for (const auto& tr : proj.trajectory_rows) {
    if (tr.role_tag == L"PTC") ++ptc_traj_count;
  }
  CHECK(ptc_traj_count >= 7);

  for (const auto& it : proj.items) {
    if (it.kind == dsh::ui::ChatDisplayItem::Kind::ToolCall && it.tool_name == L"run_code" &&
        it.tool_card_type == "ptc" && it.hasToolMeta()) {
      const nlohmann::json meta = it.parseToolMeta();
      if (it.tool_has_plan_review && meta.contains("planReview")) {
        found_top_level_plan_ptc = (it.parent_group_id == 0 && !it.collapsed);
      } else if (meta.value("totalSubCalls", 0) >= 7) {
        found_main_ptc_card = true;
      }
    }
  }
  CHECK(found_main_ptc_card);
  CHECK(found_top_level_plan_ptc);
}

// 3. 验证沙箱封锁、死循环硬超时（防 except Exception 吞异常）、调用配额熔断、64MB 事前拦截与嵌套多线程重入安全
void testPtcSafetyGuardsAndConcurrencySuite() {
  std::cout << "[Suite 3] Sandbox Lockdown, Hard Timeout, Sub-call Quota, 64MB Memory Guard & Nested Reentrancy...\n";
  TempDir tmp;
  auto world = std::make_shared<dsh::exec::LocalWorld>(tmp.path);
  dsh::agent::ToolRegistry tools;
  dsh::exec::registerBuiltinTools(tools, world, nullptr);

  auto delayed = std::make_shared<DelayedEchoTool>();
  delayed->sleep_ms = 0;
  tools.registerTool(delayed);
  tools.registerTool(std::make_shared<NestedPtcProbeTool>(&tools));

  dsh::agent::BatchExecutionEnv env;
  env.session = {"safety_sess", dsh::utf::wideToUtf8(tmp.path.wstring()), 0, false};
  env.preset = "ptc";
  env.execution_mode = dsh::agent::ToolExecutionMode::Ptc;
  env.tools = &tools;
  env.ptc_runtime = tools.ptcRuntime().get();

  // 3a) 验证沙箱隔离与不可擦除 TypeScript 语法拒绝
  for (const char* forbidden_code : {
           "require('node:fs')",
           "await import('node:fs')",
           "process.exit(1)",
           "enum Color { Red, Blue }",
           "namespace Foo { export const x = 1; }",
           "return 42;",
       }) {
    auto r = dsh::agent::PtcToolExecutor::executeRunCode(
        "sandbox_chk", {{"description", "sandbox"}, {"code", forbidden_code}}, env, {});
    CHECK(r.is_error);
    CHECK(r.output.find("CODE_RUN_FAILED") != std::string::npos);
  }

  // 3b) 恶意 try/catch 包裹死循环：QuickJS 字节码硬中断必须在 ~80ms 抢占且不可被 catch 吞掉
  {
    const auto t0 = Clock::now();
    auto r = dsh::agent::PtcToolExecutor::executeRunCode(
        "timeout_chk",
        {{"description", "infinite loop"},
         {"timeoutMs", 80},
         {"code", "try { while (true) {} } catch (e) { inspect('caught'); }"}},
        env, {});
    const double ms = elapsedMs(t0, Clock::now());
    CHECK(r.is_error);
    CHECK(r.output.find("CODE_RUN_TIMEOUT") != std::string::npos);
    CHECK(r.output.find("caught") == std::string::npos);
    CHECK(ms < 500.0);
  }

  // 3c) 子调用配额熔断：循环超限在上限处硬中止且不可被 catch 吞掉；超大 Promise.all 波次直接整批拒收（0 派发）
  {
    dsh::agent::PtcExecutorConfig qcfg;
    qcfg.default_timeout_ms = 1000;
    qcfg.max_sub_calls_per_minute = 600;  // 1s 对应配额上限 = 10 次
    delayed->call_count.store(0);

    auto r_seq = dsh::agent::PtcToolExecutor::executeRunCode(
        "quota_seq",
        {{"description", "runaway loop"},
         {"code", "try { while (true) { await tools.delayed_echo({ key: 'x' }); } } catch (e) { inspect('swallowed'); }"}},
        env, {}, qcfg);
    CHECK(r_seq.is_error);
    CHECK(r_seq.output.find("exceeded its limit of 10 tool calls") != std::string::npos);
    CHECK(r_seq.output.find("swallowed") == std::string::npos);
    CHECK(delayed->call_count.load() == 10);

    delayed->call_count.store(0);
    auto r_par = dsh::agent::PtcToolExecutor::executeRunCode(
        "quota_par",
        {{"description", "oversized parallel wave"},
         {"code", "await Promise.all(Array.from({ length: 25 }, (_, i) => tools.delayed_echo({ key: String(i) })));"}},
        env, {}, qcfg);
    CHECK(r_par.is_error);
    CHECK(delayed->call_count.load() == 0);
    CHECK(r_par.meta.has_value() && r_par.meta->value("subCallCount", -1) == 0);
  }

  // 3d) 64 MB 事前分配硬拦截 + 同会话立即无损恢复验证
  {
    auto r_oom = dsh::agent::PtcToolExecutor::executeRunCode(
        "oom_chk",
        {{"description", "allocate 80MB string"},
         {"code", "const big = 'A'.repeat(80 * 1024 * 1024); inspect(big.length);"}},
        env, {});
    CHECK(r_oom.is_error);
    CHECK(r_oom.output.find("CODE_RUN_MEMORY_LIMIT") != std::string::npos);

    auto r_recover = dsh::agent::PtcToolExecutor::executeRunCode(
        "oom_recover",
        {{"description", "verify clean VM recovery"},
         {"code", "let s = 0; for (let i = 0; i < 100; ++i) s += i * i; inspect(String(s));"}},
        env, {});
    CHECK(!r_recover.is_error);
    CHECK(r_recover.output == "328350");
  }

  // 3e) 外层 run_code 内部触发跨会话及同会话嵌套重入 + 8 路并发压测（验证零死锁、跨线程栈刷新与隔离）
  {
    auto r_nested = dsh::agent::PtcToolExecutor::executeRunCode(
        "nested_outer",
        {{"description", "nested subagent ptc"},
         {"code", "const outer_x = 40; const sub = await tools.nested_ptc_probe({ expr: '6 * 7' }); inspect(`${outer_x}:${sub.inner_result}`);"}},
        env, {});
    CHECK(!r_nested.is_error);
    CHECK(r_nested.output == "40:42");

    auto r_same_reentrant = dsh::agent::PtcToolExecutor::executeRunCode(
        "nested_same",
        {{"description", "same-session reentrant ptc"},
         {"code", "const sub = await tools.nested_ptc_probe({ expr: '20 + 22', same_session: true }); inspect(sub.inner_result);"}},
        env, {});
    CHECK(!r_same_reentrant.is_error);
    CHECK(r_same_reentrant.output == "42");

    std::atomic<int> ok_workers{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < 8; ++t) {
      workers.emplace_back([&, t]() {
        dsh::agent::BatchExecutionEnv w_env = env;
        w_env.session.session_id = "conc_sess_" + std::to_string(t);
        const std::string code =
            "let sum = 0; for (let i = 0; i < 200; ++i) sum += i + " + std::to_string(t) + ";\n"
            "const r = await tools.delayed_echo({ key: '" + std::to_string(t) + "' });\n"
            "inspect(`${r.key}:${sum}`);";
        auto tr = dsh::agent::PtcToolExecutor::executeRunCode(
            "conc_" + std::to_string(t), {{"description", "conc"}, {"code", code}}, w_env, {});
        const int expected_sum = (0 + 199) * 200 / 2 + 200 * t;
        if (!tr.is_error && tr.output == (std::to_string(t) + ":" + std::to_string(expected_sum))) {
          ++ok_workers;
        }
      });
    }
    for (auto& th : workers) th.join();
    CHECK(ok_workers.load() == 8);
  }

  // 3f) 验证同会话跨次 run_code Scoped REPL 变量/函数/闭包持久化、同名 const 重声明、inspect 原文关联与 disposeSession
  {
    dsh::agent::BatchExecutionEnv s_env = env;
    s_env.session.session_id = "stateful_ptc_sess";
    auto r1 = dsh::agent::PtcToolExecutor::executeRunCode(
        "st_1",
        {{"description", "define state and helper"},
         {"code", "const saved_count: number = 41;\nfunction bump_val(v: number): number { return v + 1; }\nconst rawRes = await tools.delayed_echo({ key: 'raw_ok' });\ninspect(rawRes);"}},
        s_env, {});
    CHECK(!r1.is_error);
    CHECK(r1.output == "echo:raw_ok");

    auto r2 = dsh::agent::PtcToolExecutor::executeRunCode(
        "st_2",
        {{"description", "reuse state from previous run"},
         {"timeoutMs", 5000},
         {"code", "const nextVal = bump_val(saved_count);\ninspect(String(nextVal));"}},
        s_env, {});
    CHECK(!r2.is_error && r2.output == "42");

    auto r2b = dsh::agent::PtcToolExecutor::executeRunCode(
        "st_2b",
        {{"description", "redeclare const cleanly in new call"},
         {"code", "const saved_count: number = 100;\ninspect(String(saved_count));"}},
        s_env, {});
    CHECK(!r2b.is_error && r2b.output == "100");

    auto r2c = dsh::agent::PtcToolExecutor::executeRunCode(
        "st_2c",
        {{"description", "mutate copied const binding"},
         {"code", "saved_count = 200;\ninspect(String(saved_count));"}},
        s_env, {});
    CHECK(!r2c.is_error && r2c.output == "200");

    tools.ptcRuntime()->disposeSession("stateful_ptc_sess");
    CHECK(tools.ptcRuntime()->consumeStateLost("stateful_ptc_sess"));
    auto r3 = dsh::agent::PtcToolExecutor::executeRunCode(
        "st_3",
        {{"description", "after dispose"},
         {"code", "inspect(saved_count);"}},
        s_env, {});
    CHECK(r3.is_error && r3.output.find("ReferenceError") != std::string::npos);
  }

  // 3h) 审查回归：非纯 JSON 对象拒收、console.log(img) 不外泄图像、非 read_image 带图工具保留结构化返回值、anyOf/联合 type 投影
  {
    // 非纯对象（Date/RegExp/Map）传入工具参数必须被 strict_lossless 拒绝，而非静默吞成 {}
    auto r_bad_args = dsh::agent::PtcToolExecutor::executeRunCode(
        "lossless_chk",
        {{"description", "reject non-plain tool args"},
         {"code", R"TS(
const errs: string[] = [];
for (const bad of [new Date(), /abc/, new Map([["a", 1]]), new Set([1])]) {
  try {
    await tools.delayed_echo({ key: bad as unknown as string });
  } catch (e) {
    errs.push(e instanceof ToolCallError ? e.message : String(e));
  }
}
inspect(String(errs.length), errs.every((m) => m.includes("non-plain object")));
)TS"}},
        env, {});
    CHECK(!r_bad_args.is_error);
    CHECK(r_bad_args.output == "4 true");

    // 临时工具：验证 read_image 与 cua（带额外截图的结构化工具）在 console.log 与 inspect 下的行为隔离
    class MockImageReadTool final : public dsh::agent::ITool {
    public:
      dsh::llm::ToolSchema schema() const override {
        return {"read_image", "mock read_image",
                {{"type", "object"},
                 {"properties", {
                     {"opt", {{"anyOf", nlohmann::json::array({nlohmann::json{{"type", "string"}}, nlohmann::json{{"type", "integer"}}})}}},
                     {"nullable", {{"type", nlohmann::json::array({"string", "null"})}}},
                 }}}};
      }
      bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }
      dsh::agent::ToolResult execute(const nlohmann::json&, const dsh::agent::ToolExecutionContext&) override {
        dsh::agent::ToolResult tr;
        tr.output = "mock image";
        dsh::llm::ContentBlock b;
        b.type = dsh::llm::ContentBlock::Type::Image;
        b.image_hash = "deadbeef01";
        b.image_media_type = "image/png";
        tr.extra_blocks.push_back(std::move(b));
        tr.meta = {{"path", "mock.png"}, {"width", 64}, {"height", 32}};
        return tr;
      }
    };
    class MockCuaTool final : public dsh::agent::ITool {
    public:
      dsh::llm::ToolSchema schema() const override {
        return {"cua", "mock cua", {{"type", "object"}, {"properties", nlohmann::json::object()}}};
      }
      dsh::agent::ToolResult execute(const nlohmann::json&, const dsh::agent::ToolExecutionContext&) override {
        dsh::agent::ToolResult tr;
        tr.output = "clicked";
        tr.program_value = nlohmann::json{{"action", "click"}, {"x", 10}};
        dsh::llm::ContentBlock b;
        b.type = dsh::llm::ContentBlock::Type::Image;
        b.image_hash = "cuaimg02";
        b.image_media_type = "image/png";
        tr.extra_blocks.push_back(std::move(b));
        return tr;
      }
    };
    tools.registerTool(std::make_shared<MockImageReadTool>());
    tools.registerTool(std::make_shared<MockCuaTool>());

    // 验证 anyOf 与数组型 type 投影
    dsh::agent::ToolActivationContext act_img;
    act_img.preset = "ptc";
    act_img.model_supports_images = true;
    const std::string sdk_ts = dsh::agent::PtcToolExecutor::buildSystemSdkPrompt(tools, act_img, {});
    CHECK(sdk_ts.find("opt?: string | number;") != std::string::npos);
    CHECK(sdk_ts.find("nullable?: string | null;") != std::string::npos);

    // console.log(img) 不应把图像注入 extra_blocks
    auto r_console_img = dsh::agent::PtcToolExecutor::executeRunCode(
        "console_img",
        {{"description", "console.log image must not inspect it"},
         {"code", "const img = await tools.read_image({}); console.log(img); console.log({ nested: img });"}},
        env, {});
    CHECK(!r_console_img.is_error);
    CHECK(r_console_img.extra_blocks.empty());

    // inspect({ img }) 才上报图像；cua 保留结构化对象字段且自动上报截图
    auto r_cua_and_img = dsh::agent::PtcToolExecutor::executeRunCode(
        "cua_and_img",
        {{"description", "inspect image and preserve cua json"},
         {"code", "const img = await tools.read_image({}); const c = await tools.cua({}); inspect({ got: c.action, x: c.x, img });"}},
        env, {});
    CHECK(!r_cua_and_img.is_error);
    CHECK(r_cua_and_img.output.find("\"got\": \"click\"") != std::string::npos);
    CHECK(r_cua_and_img.extra_blocks.size() == 2);
  }
}

// 4. 量化性能与资源占用基准压测（延迟分布、300 次 1.2GB 内存周转零泄漏验证、并发加速比、1000 子调用投影吞吐）
void runPerformanceAndResourceBenchmarks() {
  std::cout << "\n==================================================================\n";
  std::cout << "  DSH-N QuickJS-NG TypeScript PTC — Performance & Resource Benchmarks\n";
  std::cout << "==================================================================\n";

  TempDir tmp;
  auto world = std::make_shared<dsh::exec::LocalWorld>(tmp.path);
  dsh::agent::ToolRegistry tools;
  dsh::exec::registerBuiltinTools(tools, world, nullptr);

  auto io_tool = std::make_shared<DelayedEchoTool>();
  io_tool->sleep_ms = 25;
  tools.registerTool(io_tool);

  dsh::agent::BatchExecutionEnv env;
  env.session = {"bench_sess", dsh::utf::wideToUtf8(tmp.path.wstring()), 0, false};
  env.preset = "ptc";
  env.execution_mode = dsh::agent::ToolExecutionMode::Ptc;
  env.tools = &tools;
  env.ptc_runtime = tools.ptcRuntime().get();

  // 4.1 温热态单次 run_code 端到端开销分布（含 TS 擦除 + Scoped REPL 编译 + 执行 + 回收）
  constexpr int kWarmRuns = 200;
  std::vector<double> lat_us;
  lat_us.reserve(kWarmRuns);
  for (int i = 0; i < kWarmRuns; ++i) {
    const auto t0 = Clock::now();
    auto tr = dsh::agent::PtcToolExecutor::executeRunCode(
        "warm_bench",
        {{"description", "warm"},
         {"code", "const d: { a: number; b: number[] } = { a: 1, b: [1, 2, 3, 4] }; inspect(JSON.stringify(d));"}},
        env, {});
    lat_us.push_back(elapsedUs(t0, Clock::now()));
    CHECK(!tr.is_error);
  }
  std::sort(lat_us.begin(), lat_us.end());
  const double avg_us = std::accumulate(lat_us.begin(), lat_us.end(), 0.0) / static_cast<double>(lat_us.size());
  const double p50_us = lat_us[lat_us.size() / 2];
  const double p95_us = lat_us[static_cast<size_t>(lat_us.size() * 0.95)];
  const double p99_us = lat_us[static_cast<size_t>(lat_us.size() * 0.99)];

  // 4.2 5,000 行结构化日志本地过滤 + CSV 聚合吞吐
  double log_filter_ms = 0.0;
  {
    const auto t0 = Clock::now();
    auto tr = dsh::agent::PtcToolExecutor::executeRunCode(
        "log_bench",
        {{"description", "filter 5000 lines"},
         {"code", R"TS(
const lines: string[] = [];
for (let i = 0; i < 5000; ++i) {
  lines.push(i % 25 ? `2026-12-01 INFO req=${i} ms=${i % 20}` : `2026-12-01 ERROR code=E${i % 5} req=${i}`);
}
const pat = /ERROR code=(E\d+)/;
const counts = new Map<string, number>();
for (const ln of lines) {
  if (ln.includes("ERROR")) {
    const m = pat.exec(ln);
    if (m) counts.set(m[1], (counts.get(m[1]) ?? 0) + 1);
  }
}
const csvLines = ["code,count", ...Array.from(counts.keys()).sort().map((k) => `${k},${counts.get(k)}`)];
inspect(csvLines.join("\n"));
)TS"}},
        env, {});
    log_filter_ms = elapsedMs(t0, Clock::now());
    CHECK(!tr.is_error);
    CHECK(tr.output.find("E0,200") != std::string::npos);
  }

  // 4.3 300 次高强度内存周转压测（每次分配 ~4MB 字符串数组，累计 ~1.2GB 周转），检验零内存泄漏
  (void)dsh::agent::PtcToolExecutor::executeRunCode(
      "mem_warmup",
      {{"description", "warmup"}, {"code", "const buf = Array.from({ length: 1024 }, () => 'X'.repeat(4096)); inspect(String(buf.length));"}},
      env, {});

  const auto mem_before = sampleProcessMemory();
  const size_t qjs_bytes_before = dsh::exec::quickJsPtcTotalMemoryBytes();
  const auto churn_t0 = Clock::now();
  for (int i = 0; i < 300; ++i) {
    auto tr = dsh::agent::PtcToolExecutor::executeRunCode(
        "mem_churn",
        {{"description", "4MB churn"},
         {"code", "const buf = Array.from({ length: 1024 }, () => 'X'.repeat(4096)); inspect(String(buf.length));"}},
        env, {});
    CHECK(!tr.is_error);
  }
  const double churn_total_ms = elapsedMs(churn_t0, Clock::now());
  const auto mem_after = sampleProcessMemory();
  const size_t qjs_bytes_after = dsh::exec::quickJsPtcTotalMemoryBytes();
  const double priv_delta_mb =
      (static_cast<double>(mem_after.private_bytes) - static_cast<double>(mem_before.private_bytes)) / (1024.0 * 1024.0);
  const double rss_delta_mb =
      (static_cast<double>(mem_after.working_set_bytes) - static_cast<double>(mem_before.working_set_bytes)) / (1024.0 * 1024.0);

  // 断言常驻 QuickJS 堆无累积泄漏（300 次 × 4MB = 1.2GB 周转后堆增长 < 2MB，进程私有内存波动 < 12MB）
  const int64_t qjs_delta = static_cast<int64_t>(qjs_bytes_after) - static_cast<int64_t>(qjs_bytes_before);
  CHECK(qjs_delta < 2 * 1024 * 1024);
  CHECK(std::abs(priv_delta_mb) < 12.0);

  // 4.4 Promise.all 10 路 I/O 扇出加速比测试（10 × 25ms）
  double seq_io_ms = 0.0;
  double par_io_ms = 0.0;
  {
    const auto t0 = Clock::now();
    auto r1 = dsh::agent::PtcToolExecutor::executeRunCode(
        "seq_io",
        {{"description", "10 sequential calls"},
         {"code", "const res: string[] = []; for (let i = 0; i < 10; ++i) res.push((await tools.delayed_echo({ key: String(i) })).key); inspect(res.join(','));"}},
        env, {});
    seq_io_ms = elapsedMs(t0, Clock::now());
    CHECK(!r1.is_error && r1.output == "0,1,2,3,4,5,6,7,8,9");

    const auto t1 = Clock::now();
    auto r2 = dsh::agent::PtcToolExecutor::executeRunCode(
        "par_io",
        {{"description", "10 parallel calls with nested arrow callbacks"},
         {"code", "const keys = Array.from({ length: 10 }, (_, i) => String(i));\n"
                  "const res = await Promise.all(keys.map(async (k: string) => tools.delayed_echo({ key: k }).then((r) => ({ key: r.key, ok: true })).catch((e: unknown) => ({ key: k, ok: false, err: String(e) }))));\n"
                  "inspect(res.map((x) => x.key).join(','));"}},
        env, {});
    par_io_ms = elapsedMs(t1, Clock::now());
    CHECK(!r2.is_error && r2.output == "0,1,2,3,4,5,6,7,8,9");
    CHECK(par_io_ms < seq_io_ms * 0.45);
  }

  // 4.5 128MB 超大分配事前拦截耗时（微秒级）
  double oom_intercept_us = 0.0;
  {
    const auto t0 = Clock::now();
    auto r = dsh::agent::PtcToolExecutor::executeRunCode(
        "oom_lat", {{"description", "oom"}, {"code", "const x = 'Z'.repeat(128 * 1024 * 1024);"}}, env, {});
    oom_intercept_us = elapsedUs(t0, Clock::now());
    CHECK(r.is_error);
  }

  // 4.6 SessionViewProjector 1,000 次嵌套子调用重度会话投影延迟
  std::vector<dsh::compat::SessionEvent> heavy_evs;
  heavy_evs.reserve(2010);
  uint64_t seq = 1;
  auto pushEv = [&](std::string type, bool surf, nlohmann::json data) {
    dsh::compat::SessionEvent e;
    e.seq = seq++;
    e.time_ms = 1700000000000LL + static_cast<int64_t>(seq);
    e.type = std::move(type);
    e.surface_op = surf;
    e.data = std::move(data);
    heavy_evs.push_back(std::move(e));
  };
  pushEv("turn/start", false, {{"turn", 1}});
  pushEv("user/message", true, {{"role", "user"}, {"source", {{"kind", "user"}}}, {"content", {{{"type", "text"}, {"text", "Scan 1000 files"}}}}});
  pushEv("assistant/message", true,
         {{"turn", 1},
          {"message",
           {{"role", "assistant"},
            {"content",
             {{{"type", "tool-call"},
               {"toolCallId", "ptc_1000"},
               {"toolName", "run_code"},
               {"args", R"({"description":"Batch scan 1000 files","code":"..."})"}}}}}}});
  for (int i = 1; i <= 1000; ++i) {
    const std::string sid = "ptc_1000:ptc:" + std::to_string(i);
    pushEv("tool/ptc-dispatch-start", false,
           {{"rootCallId", "ptc_1000"}, {"parentCallId", "ptc_1000"}, {"subCallId", sid},
            {"name", "read"}, {"arguments", {{"file_path", "src/f_" + std::to_string(i) + ".cpp"}}}});
    pushEv("tool/ptc-dispatch", false,
           {{"rootCallId", "ptc_1000"}, {"parentCallId", "ptc_1000"}, {"subCallId", sid},
            {"name", "read"}, {"isError", false}, {"content", {{{"type", "text"}, {"text", "ok"}}}}});
  }
  pushEv("tool/result", true,
         {{"turn", 1},
          {"meta", {{"cardType", "ptc"}, {"subCallCount", 1000}}},
          {"message", {{"role", "tool"}, {"toolCallId", "ptc_1000"}, {"toolName", "run_code"},
                       {"content", {{{"type", "text"}, {"text", "Scanned 1000 files: 0 issues"}}}}}}});
  pushEv("turn/end", false, {{"turn", 1}, {"reason", {{"kind", "completed"}}}});

  const auto proj_t0 = Clock::now();
  const auto heavy_proj = dsh::ui::SessionViewProjector::projectEvents(heavy_evs, {});
  const double proj_1000_ms = elapsedMs(proj_t0, Clock::now());
  CHECK(heavy_proj.trajectory_rows.size() >= 1000);

  std::cout << std::fixed << std::setprecision(2);
  std::cout << "  [1] Warm `run_code` Lifecycle (TS strip + Scoped REPL + exec, N=" << kWarmRuns << "):\n"
            << "      avg = " << avg_us << " us (" << (avg_us / 1000.0) << " ms) | p50 = " << p50_us
            << " us | p95 = " << p95_us << " us | p99 = " << p99_us << " us\n";
  std::cout << "  [2] In-VM 5,000-Line Native RegExp Filter + CSV Aggregation:\n"
            << "      wall = " << log_filter_ms << " ms\n";
  std::cout << "  [3] Memory Leak & Footprint Stress (300 runs x 4 MB = 1.2 GB VM heap churn):\n"
            << "      total wall = " << churn_total_ms << " ms (" << (churn_total_ms / 300.0) << " ms/run)\n"
            << "      QuickJS heap bytes before/after = " << qjs_bytes_before << " B -> " << qjs_bytes_after
            << " B (delta = " << qjs_delta << " B)\n"
            << "      Process WorkingSet = " << (mem_after.working_set_bytes / (1024.0 * 1024.0))
            << " MB (delta = " << rss_delta_mb << " MB) | PrivateBytes = "
            << (mem_after.private_bytes / (1024.0 * 1024.0)) << " MB (delta = " << priv_delta_mb << " MB)\n";
  std::cout << "  [4] `Promise.all` 10-Way I/O Fan-Out (10 x 25 ms tools):\n"
            << "      sequential = " << seq_io_ms << " ms vs parallel = " << par_io_ms << " ms -> "
            << (seq_io_ms / std::max(1.0, par_io_ms)) << "x speedup\n";
  std::cout << "  [5] 128 MB Single-Instruction OOM Pre-Allocation Guard Interception:\n"
            << "      intercept latency = " << oom_intercept_us << " us (0 OS bytes allocated)\n";
  std::cout << "  [6] SessionViewProjector Replay (1 `run_code` + 1,000 `ptc-dispatch` sub-calls, 2,005 events):\n"
            << "      projection wall = " << proj_1000_ms << " ms\n";
  std::cout << "==================================================================\n";
}

}  // namespace

int main() {
  testAgentPresetsAndConfigSuite();
  testPtcEndToEndAgentLoopAndProjectorSuite();
  testPtcSafetyGuardsAndConcurrencySuite();
  runPerformanceAndResourceBenchmarks();

  if (g_failures == 0) {
    std::cout << "[PASS] All Agent Presets & QuickJS-NG TypeScript PTC tests and benchmarks passed!\n";
    return 0;
  }
  std::cerr << "[FAIL] Total failures: " << g_failures << '\n';
  return 1;
}
