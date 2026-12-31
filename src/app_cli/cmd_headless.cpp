#include "app_cli/cli_commands.h"
#include "app_cli/headless_runtime.h"

#include "agent/session_reference.h"
#include "base/crypto.h"
#include "base/log.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "llm/auxiliary_model.h"
#include "plugin/services/mcp_manager_service.h"
#include "proto/rpc/stdio_frame_channel.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#include <io.h>
#include <stdio.h>
#else
#include <unistd.h>
#endif

namespace dsh::cli {

namespace {

constexpr size_t kMaxProjectedStringBytes = 8 * 1024;
constexpr size_t kMaxProjectedEventBytes = 32 * 1024;
constexpr int kMaxProjectedDepth = 64;
constexpr int kExitLeaseBusy = 75;  // EX_TEMPFAIL：区分会话写租约被其他进程占用

bool isStdinInteractiveTty() noexcept {
#ifdef _WIN32
  return _isatty(_fileno(stdin)) != 0;
#else
  return ::isatty(STDIN_FILENO) != 0;
#endif
}

std::string readAllStdinUtf8() {
  std::ostringstream ss;
  ss << std::cin.rdbuf();
  return ss.str();
}

std::string canonicalizeCwdUtf8(const std::filesystem::path& p) {
  std::error_code ec;
  auto abs = std::filesystem::absolute(p, ec);
  if (ec) abs = p;
  auto weak = std::filesystem::weakly_canonical(abs, ec);
  return utf::wideToUtf8((ec ? abs : weak).wstring());
}

bool sameDirectoryCanonical(std::string_view a, std::string_view b) {
  if (a.empty() || b.empty()) return false;
  const std::filesystem::path pa(utf::utf8ToWide(a));
  const std::filesystem::path pb(utf::utf8ToWide(b));
  std::error_code ec1;
  std::error_code ec2;
  if (std::filesystem::exists(pa, ec1) && std::filesystem::exists(pb, ec2) && !ec1 && !ec2) {
    std::error_code eq_ec;
    if (std::filesystem::equivalent(pa, pb, eq_ec) && !eq_ec) return true;
  }
  return canonicalizeCwdUtf8(pa) == canonicalizeCwdUtf8(pb);
}

std::optional<std::string> parsePermissionPresetArg(std::string_view mode) {
  if (mode == "read-only" || mode == "readonly") return std::string{"read-only"};
  if (mode == "workspace-write" || mode == "default") return std::string{"workspace-write"};
  if (mode == "danger-full-access" || mode == "bypassPermissions" || mode == "full-access") {
    return std::string{"danger-full-access"};
  }
  if (mode == "auto") return std::string{"auto"};
  return std::nullopt;
}

bool isValidApprovalPolicy(std::string_view p) noexcept {
  return p == "never" || p == "on-request" || p == "on-failure" || p == "untrusted" || p == "auto";
}

// 按 UTF-8 码点边界安全截断单串，并记录是否发生截断
std::string boundStringBytes(std::string_view s, size_t max_bytes, bool& truncated) {
  if (s.size() <= max_bytes) return std::string(s);
  truncated = true;
  return utf::capUtf8Prefix(s, max_bytes);
}

nlohmann::json boundJsonValue(const nlohmann::json& val,
                              size_t max_str_bytes,
                              bool& truncated,
                              int depth = 0) {
  if (val.is_string()) {
    return boundStringBytes(val.get_ref<const std::string&>(), max_str_bytes, truncated);
  }
  if (val.is_array()) {
    if (depth >= kMaxProjectedDepth) {
      truncated = true;
      return "[truncated: depth]";
    }
    nlohmann::json out = nlohmann::json::array();
    for (const auto& item : val) {
      out.push_back(boundJsonValue(item, max_str_bytes, truncated, depth + 1));
    }
    return out;
  }
  if (val.is_object()) {
    if (depth >= kMaxProjectedDepth) {
      truncated = true;
      return "[truncated: depth]";
    }
    nlohmann::json out = nlohmann::json::object();
    for (const auto& [k, v] : val.items()) {
      out[boundStringBytes(k, max_str_bytes, truncated)] =
          boundJsonValue(v, max_str_bytes, truncated, depth + 1);
    }
    return out;
  }
  return val;
}

// NDJSON 行长度限制：
// 单键/单串 8 KiB，整行（含换行）32 KiB，超限时先降级仅保留标量字段，再降级 {type, truncated: true}
std::string formatBoundedNdjsonLine(const nlohmann::json& event) {
  constexpr size_t kLineLimit = kMaxProjectedEventBytes - 1;
  bool truncated = false;
  nlohmann::json bounded = boundJsonValue(event, kMaxProjectedStringBytes, truncated);
  if (truncated) bounded["truncated"] = true;

  std::string line = bounded.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  if (line.size() <= kLineLimit) return line;

  nlohmann::json scalars = nlohmann::json::object();
  for (const auto& [k, v] : bounded.items()) {
    if (v.is_null() || (!v.is_object() && !v.is_array())) {
      scalars[k] = v;
    }
  }
  scalars["truncated"] = true;
  std::string short_line = scalars.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  if (short_line.size() <= kLineLimit) return short_line;

  nlohmann::json minimal = {
      {"type", event.value("type", "event")},
      {"truncated", true},
  };
  return minimal.dump();
}

nlohmann::json parseToolArgsForProjection(const std::string& raw) {
  if (raw.empty()) return nlohmann::json::object();
  auto parsed = nlohmann::json::parse(raw, nullptr, false);
  if (parsed.is_discarded()) return raw;
  return parsed;
}

struct StepUsageAccumulator {
  bool has_sample = false;
  bool complete = true;
  int64_t input_tokens = 0;
  int64_t output_tokens = 0;
  std::optional<int64_t> total_tokens;
  std::optional<int64_t> cache_read_tokens;
  std::optional<int64_t> cache_write_tokens;
  std::optional<int64_t> reasoning_tokens;

  void addSample(const nlohmann::json* usage_obj) {
    if (usage_obj == nullptr || !usage_obj->is_object() ||
        !usage_obj->contains("inputTokens") || !usage_obj->contains("outputTokens")) {
      complete = false;
      return;
    }
    const int64_t in_t = usage_obj->value("inputTokens", int64_t{0});
    const int64_t out_t = usage_obj->value("outputTokens", int64_t{0});
    auto optField = [&](const char* key) -> std::optional<int64_t> {
      if (usage_obj->contains(key) && (*usage_obj)[key].is_number_integer()) {
        return (*usage_obj)[key].get<int64_t>();
      }
      return std::nullopt;
    };
    const auto tot = optField("totalTokens");
    const auto cr = optField("cacheReadTokens");
    const auto cw = optField("cacheWriteTokens");
    const auto rt = optField("reasoningTokens");

    if (!has_sample) {
      has_sample = true;
      input_tokens = in_t;
      output_tokens = out_t;
      total_tokens = tot;
      cache_read_tokens = cr;
      cache_write_tokens = cw;
      reasoning_tokens = rt;
      return;
    }

    input_tokens += in_t;
    output_tokens += out_t;
    auto sumOpt = [](std::optional<int64_t>& acc, const std::optional<int64_t>& rhs) {
      if (acc.has_value() && rhs.has_value()) *acc += *rhs;
      else acc.reset();
    };
    sumOpt(total_tokens, tot);
    sumOpt(cache_read_tokens, cr);
    sumOpt(cache_write_tokens, cw);
    sumOpt(reasoning_tokens, rt);
  }

  std::optional<nlohmann::json> toJsonIfComplete() const {
    if (!complete || !has_sample) return std::nullopt;
    nlohmann::json u = {
        {"inputTokens", input_tokens},
        {"outputTokens", output_tokens},
    };
    if (total_tokens.has_value()) u["totalTokens"] = *total_tokens;
    if (cache_read_tokens.has_value()) u["cacheReadTokens"] = *cache_read_tokens;
    if (cache_write_tokens.has_value()) u["cacheWriteTokens"] = *cache_write_tokens;
    if (reasoning_tokens.has_value()) u["reasoningTokens"] = *reasoning_tokens;
    return u;
  }

  void reset() { *this = StepUsageAccumulator{}; }
};

const nlohmann::json* extractStreamUsage(const nlohmann::json& data) {
  if (data.contains("usage") && data["usage"].is_object()) {
    return &data["usage"];
  }
  if (data.contains("stream") && data["stream"].is_array()) {
    const auto& stream = data["stream"];
    for (auto it = stream.rbegin(); it != stream.rend(); ++it) {
      if (it->is_object() && it->value("type", "") == "usage" &&
          it->contains("usage") && (*it)["usage"].is_object()) {
        return &(*it)["usage"];
      }
    }
  }
  return nullptr;
}

bool rawArgvRequestsJson(int start_idx, int argc, char** argv) noexcept {
  for (int i = start_idx; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--") return false;
    if (arg == "--json") return true;
    if (arg == "--session-id" || arg == "--permission-mode" ||
        arg == "--approval-policy" || arg == "--add-dir" ||
        arg == "--provider" || arg == "--model" || arg == "--effort" ||
        arg == "--preset" || arg == "--max-steps" || arg == "--patch") {
      ++i;
    }
  }
  return false;
}

int emitHeadlessFailure(std::string_view message, bool json_mode, int exit_code = 1) {
  if (json_mode) {
    const std::string line = formatBoundedNdjsonLine({
        {"type", "error"},
        {"message", std::string(message)},
    });
    std::cout << line << '\n' << std::flush;
  }
  std::cerr << "dsh: " << message << '\n';
  return exit_code;
}

}  // namespace

int cmdHeadlessRun(int start_idx, int argc, char** argv) {
  const bool json_early = rawArgvRequestsJson(start_idx, argc, argv);
  if (json_early) {
    proto::rpc::StdioFrameChannel::hardenProcessStdioForRpc();
  }
  log::Config log_cfg;
  log_cfg.min_level = log::Level::Warn;
  log_cfg.stderr_enabled = true;
  log::configure(log_cfg);

  bool json_mode = false;
  std::optional<std::string> session_id_opt;
  std::optional<std::string> permission_mode_opt;
  std::optional<std::string> approval_policy_opt;
  std::string provider_override;
  std::string model_override;
  std::string effort_override;
  std::string preset_override;
  std::string patch_file_path;
  bool dump_config = false;
  bool dump_default_config = false;
  bool dump_config_schema = false;
  int max_steps_override = 0;
  std::vector<std::string> add_dirs;
  std::vector<std::string> task_words;
  bool positional_only = false;

  for (int i = start_idx; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (!positional_only) {
      if (arg == "--") {
        positional_only = true;
        continue;
      }
      if (arg == "-h" || arg == "--help") {
        std::cout
            << "Usage: dsh_cli --profile headless [options] [task...]\n"
            << "Options:\n"
            << "  --json                        Write NDJSON run events to stdout\n"
            << "  --session-id <id>             Adopt persisted session with exact id\n"
            << "  --permission-mode <preset>    read-only | workspace-write | danger-full-access\n"
            << "  --approval-policy <policy>    never | on-request | on-failure | untrusted\n"
            << "  --add-dir <path>              Allow additional absolute directory under workspace-write\n"
            << "  --provider <id>               Override provider route\n"
            << "  --model <id>                  Override model id\n"
            << "  --effort <level>              Override reasoning effort\n"
    << "  --preset <id>                 Select agent preset (e.g. ptc, chat, standard, minimal)\n"
            << "  --max-steps <n>               Override max steps per turn\n"
            << "  --patch <file>                Apply JSON/YAML config override file for this run\n"
            << "  --dump-config                 Print resolved effective configuration as JSON and exit\n"
            << "  --dump-default-config         Print default configuration as JSON and exit\n"
            << "  --dump-config-schema          Print configuration JSON Schema and exit\n";
        return 0;
      }
      if (arg == "--dump-config") {
        dump_config = true;
        continue;
      }
      if (arg == "--dump-default-config") {
        dump_default_config = true;
        continue;
      }
      if (arg == "--dump-config-schema") {
        dump_config_schema = true;
        continue;
      }
      if (arg == "--patch") {
        if (i + 1 >= argc) return emitHeadlessFailure("--patch requires a file path", json_early);
        patch_file_path = argv[++i];
        continue;
      }
      if (arg == "--json") {
        json_mode = true;
        continue;
      }
      if (arg == "--session-id") {
        if (i + 1 >= argc) return emitHeadlessFailure("--session-id requires a non-empty session id", json_early);
        session_id_opt = std::string(argv[++i]);
        continue;
      }
      if (arg == "--permission-mode") {
        if (i + 1 >= argc) return emitHeadlessFailure("--permission-mode requires a preset name", json_early);
        permission_mode_opt = std::string(argv[++i]);
        continue;
      }
      if (arg == "--approval-policy") {
        if (i + 1 >= argc) return emitHeadlessFailure("--approval-policy requires a policy value", json_early);
        approval_policy_opt = std::string(argv[++i]);
        continue;
      }
      if (arg == "--add-dir") {
        if (i + 1 >= argc) return emitHeadlessFailure("--add-dir requires an absolute directory path", json_early);
        add_dirs.emplace_back(argv[++i]);
        continue;
      }
      if (arg == "--provider") {
        if (i + 1 >= argc) return emitHeadlessFailure("--provider requires a provider id", json_early);
        provider_override = argv[++i];
        continue;
      }
      if (arg == "--model") {
        if (i + 1 >= argc) return emitHeadlessFailure("--model requires a model id", json_early);
        model_override = argv[++i];
        continue;
      }
      if (arg == "--effort") {
        if (i + 1 >= argc) return emitHeadlessFailure("--effort requires a reasoning effort level", json_early);
        effort_override = argv[++i];
        continue;
      }
      if (arg == "--preset") {
        if (i + 1 >= argc) return emitHeadlessFailure("--preset requires a preset id", json_early);
        preset_override = argv[++i];
        continue;
      }
      if (arg == "--max-steps") {
        if (i + 1 >= argc) return emitHeadlessFailure("--max-steps requires a positive integer", json_early);
        const char* raw_n = argv[++i];
        char* endp = nullptr;
        const long parsed_n = std::strtol(raw_n, &endp, 10);
        if (!raw_n || !*raw_n || (endp && *endp != '\0') || parsed_n <= 0 || parsed_n > 500) {
          return emitHeadlessFailure("--max-steps must be an integer in [1, 500]", json_early);
        }
        max_steps_override = static_cast<int>(parsed_n);
        continue;
      }
      if (arg.starts_with('-')) {
        return emitHeadlessFailure("unknown option '" + std::string(arg) + "'", json_early);
      }
    }
    task_words.emplace_back(arg);
  }

  if (json_mode) {
    proto::rpc::StdioFrameChannel::hardenProcessStdioForRpc();
  }

  // 处理配置诊断导出开关（--dump-config / --dump-default-config / --dump-config-schema）
  auto serializeUiConfigSummary = [](const compat::NativeUiConfig& c) -> nlohmann::json {
    nlohmann::json mcps = nlohmann::json::array();
    for (const auto& m : c.mcp_servers) {
      mcps.push_back({{"name", m.name}, {"transport", m.transport}, {"url", m.url}, {"command", m.command}, {"disabled", m.disabled}});
    }
    nlohmann::json lsps = nlohmann::json::array();
    for (const auto& l : c.lsp_servers) {
      lsps.push_back({{"languageId", l.language_id}, {"command", l.command}, {"args", l.args}});
    }
    auto choiceJson = [](const compat::AuxiliaryModelChoice& choice) -> nlohmann::json {
      switch (choice.kind) {
        case compat::AuxiliaryModelChoiceKind::Automatic: return "automatic";
        case compat::AuxiliaryModelChoiceKind::Primary: return "primary";
        case compat::AuxiliaryModelChoiceKind::Auxiliary: return "auxiliary";
        case compat::AuxiliaryModelChoiceKind::Exact:
          return {{"provider", choice.provider}, {"model", choice.model}};
        case compat::AuxiliaryModelChoiceKind::Default: break;
      }
      return "default";
    };
    auto taskJson = [&choiceJson](const compat::AuxiliaryModelTaskConfig& task) {
      return nlohmann::json{{"model", choiceJson(task.model)},
                            {"reasoningEffort", task.reasoning_effort ? nlohmann::json(*task.reasoning_effort) : nlohmann::json(nullptr)}};
    };
    nlohmann::json auxiliary_tasks = nlohmann::json::object();
    for (const auto& desc : llm::auxiliaryTaskDescriptors()) {
      const auto it = c.auxiliary_tasks.find(desc.id);
      auxiliary_tasks[desc.id] = taskJson(it == c.auxiliary_tasks.end() ? compat::AuxiliaryModelTaskConfig{} : it->second);
    }
    for (const auto& [id, task] : c.auxiliary_tasks) {
      if (!auxiliary_tasks.contains(id)) auxiliary_tasks[id] = taskJson(task);
    }
    nlohmann::json auxiliary_candidates = nlohmann::json::array();
    const auto& candidates = c.auxiliary_model.candidates_configured ? c.auxiliary_model.candidates
                                                                     : llm::defaultAuxiliaryCandidates();
    for (const auto& candidate : candidates) {
      auxiliary_candidates.push_back({{"provider", candidate.provider}, {"model", candidate.model}});
    }
    nlohmann::json auxiliary_model = {
        {"model", choiceJson(c.auxiliary_model.model)},
        {"reasoningEffort", c.auxiliary_model.reasoning_effort ? nlohmann::json(*c.auxiliary_model.reasoning_effort)
                                                                : nlohmann::json(nullptr)},
        {"candidatesConfigured", c.auxiliary_model.candidates_configured},
        {"candidates", std::move(auxiliary_candidates)},
    };
    auto compactionPolicyJson = [](const compat::ResolvedCompactionPolicy& p) {
      nlohmann::json limits = {{"thresholdChars", p.summary_limit_threshold_chars},
                               {"headChars", p.summary_limit_head_chars},
                               {"tailChars", p.summary_limit_tail_chars}};
      return nlohmann::json{
          {"thresholdRatio", p.threshold_ratio},
          {"headroomTokens", p.headroom_tokens},
          {"retainTail", p.retain_tail},
          {"retainRatio", p.retain_ratio ? nlohmann::json(*p.retain_ratio) : nlohmann::json(nullptr)},
          {"retainTokens", p.retain_tokens ? nlohmann::json(*p.retain_tokens) : nlohmann::json(nullptr)},
          {"quoteRatio", p.quote_ratio},
          {"quoteTokens", p.quote_tokens},
          {"quoteBeforeSummary", p.quote_before_summary},
          {"includeFailedToolCalls", p.include_failed_tool_calls},
          {"summarizationProvider", p.summarization_provider},
          {"summarizationModel", p.summarization_model},
          {"maxTokens", p.max_tokens},
          {"minSummaryTokens", p.min_summary_tokens},
          {"maxSummaryOmissions", p.max_summary_omissions},
          {"summaryToolResultLimits", std::move(limits)},
          {"maxPressureFailures", p.max_pressure_failures},
          {"maxOverflowRetries", p.max_overflow_retries},
      };
    };
    nlohmann::json compaction_basic = {{"valid", c.compaction_basic_valid}, {"error", c.compaction_basic_error}};
    auto compact_resolved = c.compaction_basic_valid ? compat::resolveCompactionBasicConfig(c.compaction_basic)
                                                     : Result<compat::ResolvedCompactionConfig>{
                                                           Error::make(ErrorDomain::Format, "COMPACTION_CONFIG_INVALID",
                                                                       c.compaction_basic_error)};
    if (compact_resolved.ok()) {
      nlohmann::json policies = nlohmann::json::array();
      for (const auto& p : compact_resolved.value().model_policies) {
        policies.push_back({{"provider", p.provider}, {"model", p.model}, {"policy", compactionPolicyJson(p.policy)}});
      }
      compaction_basic["auto"] = compact_resolved.value().auto_enabled;
      compaction_basic["policy"] = compactionPolicyJson(compact_resolved.value().defaults);
      compaction_basic["modelPolicies"] = std::move(policies);
    } else {
      compaction_basic["auto"] = false;
    }

    return {
        {"defaultProvider", c.default_provider},
        {"defaultModel", c.default_model},
        {"defaultReasoningEffort", c.default_reasoning_effort},
        {"defaultPermissionMode", c.default_permission_mode},
        {"defaultAgentPreset", agent::AgentPresetRegistry::shared().resolveEffectiveDefault(
                                    c.default_agent_preset, /*coding_tools_enabled=*/true,
                                    c.legacy_enabled.value_or(false), c.deployment_agent_preset,
                                    c.chat_enabled.value_or(false))},
        {"maxAgentSteps", c.max_agent_steps},
        {"autoCompactTokens", c.auto_compact_tokens},
        {"maxSubagentDepth", c.max_subagent_depth},
        {"language", c.language},
        {"themePreference", c.theme_preference},
        {"mcpServers", std::move(mcps)},
        {"lspServers", std::move(lsps)},
        {"auxiliaryModel", std::move(auxiliary_model)},
        {"auxiliaryTasks", std::move(auxiliary_tasks)},
        {"compactionBasic", std::move(compaction_basic)},
    };
  };
  if (dump_config_schema) {
    nlohmann::json schema = {
        {"$schema", "https://json-schema.org/draft/2020-12/schema"},
        {"title", "DSH-N Configuration"},
        {"type", "object"},
        {"properties", {
            {"defaultProvider", {{"type", "string"}}},
            {"defaultModel", {{"type", "string"}}},
            {"defaultReasoningEffort", {{"type", "string"}, {"enum", nlohmann::json::array({"off", "low", "medium", "high"})}}},
            {"defaultPermissionMode", {{"type", "string"}, {"enum", nlohmann::json::array({"read-only", "workspace-write", "auto", "danger-full-access"})}}},
            {"defaultAgentPreset", {{"type", "string"}}},
            {"maxAgentSteps", {{"type", "integer"}, {"minimum", 0}}},
            {"autoCompactTokens", {{"type", "integer"}, {"minimum", 0}}},
            {"maxSubagentDepth", {{"type", "integer"}, {"minimum", 0}}},
            {"mcpServers", {{"type", "array"}}},
            {"lspServers", {{"type", "array"}}},
            {"auxiliaryModel", {{"type", "object"}}},
            {"auxiliaryTasks", {{"type", "object"}}},
            {"compactionBasic", {{"type", "object"}}},
        }},
    };
    std::cout << schema.dump(2) << '\n';
    return 0;
  }
  if (dump_default_config) {
    compat::NativeUiConfig def_cfg;
    std::cout << serializeUiConfigSummary(def_cfg).dump(2) << '\n';
    return 0;
  }
  if (dump_config) {
    compat::ConfigStore store(compat::resolveDshHome());
    auto loaded = store.load();
    compat::NativeUiConfig cur = loaded ? loaded.value() : compat::NativeUiConfig{};
    if (!patch_file_path.empty()) {
      std::ifstream pf(std::filesystem::path(utf::utf8ToWide(patch_file_path)), std::ios::binary);
      if (!pf.is_open()) return emitHeadlessFailure("cannot open --patch file: " + patch_file_path, json_mode);
      auto pj = nlohmann::json::parse(pf, nullptr, false);
      if (pj.is_object()) {
        if (pj.contains("defaultProvider") && pj["defaultProvider"].is_string()) cur.default_provider = pj["defaultProvider"];
        if (pj.contains("defaultModel") && pj["defaultModel"].is_string()) cur.default_model = pj["defaultModel"];
        if (pj.contains("defaultAgentPreset") && pj["defaultAgentPreset"].is_string()) {
          cur.default_agent_preset = pj["defaultAgentPreset"];
          cur.selected_agent_preset = cur.default_agent_preset;
        }
        if (pj.contains("defaultPermissionMode") && pj["defaultPermissionMode"].is_string()) cur.default_permission_mode = pj["defaultPermissionMode"];
        if (pj.contains("maxAgentSteps") && pj["maxAgentSteps"].is_number_integer()) cur.max_agent_steps = pj["maxAgentSteps"];
      }
    }
    std::cout << serializeUiConfigSummary(cur).dump(2) << '\n';
    return 0;
  }

  // 解析 --patch 覆盖（支持 JSON 补丁与简单 key: value YAML 补丁）
  if (!patch_file_path.empty()) {
    std::ifstream pf(std::filesystem::path(utf::utf8ToWide(patch_file_path)), std::ios::binary);
    if (!pf.is_open()) return emitHeadlessFailure("cannot open --patch file: " + patch_file_path, json_mode);
    std::ostringstream pss;
    pss << pf.rdbuf();
    const std::string raw_patch = pss.str();
    auto pj = nlohmann::json::parse(raw_patch, nullptr, false);
    if (pj.is_object()) {
      if (provider_override.empty() && pj.contains("defaultProvider") && pj["defaultProvider"].is_string())
        provider_override = pj["defaultProvider"].get<std::string>();
      if (model_override.empty() && pj.contains("defaultModel") && pj["defaultModel"].is_string())
        model_override = pj["defaultModel"].get<std::string>();
      if (preset_override.empty() && pj.contains("defaultAgentPreset") && pj["defaultAgentPreset"].is_string())
        preset_override = pj["defaultAgentPreset"].get<std::string>();
      if (max_steps_override == 0 && pj.contains("maxAgentSteps") && pj["maxAgentSteps"].is_number_integer())
        max_steps_override = pj["maxAgentSteps"].get<int>();
    } else {
      std::istringstream yss(raw_patch);
      std::string yline;
      while (std::getline(yss, yline)) {
        const size_t colon = yline.find(':');
        if (colon == std::string::npos) continue;
        std::string k = yline.substr(0, colon);
        std::string v = yline.substr(colon + 1);
        auto trimS = [](std::string& s) {
          while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '"' || s.front() == '\'')) s.erase(s.begin());
          while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '"' || s.back() == '\'')) s.pop_back();
        };
        trimS(k);
        trimS(v);
        if (k == "defaultProvider" && provider_override.empty()) provider_override = v;
        else if (k == "defaultModel" && model_override.empty()) model_override = v;
        else if (k == "defaultAgentPreset" && preset_override.empty()) preset_override = v;
        else if (k == "maxAgentSteps" && max_steps_override == 0) max_steps_override = std::atoi(v.c_str());
      }
    }
  }

  if (session_id_opt.has_value()) {
    std::string trimmed = *session_id_opt;
    trimmed.erase(0, trimmed.find_first_not_of(" \t\r\n"));
    if (trimmed.empty()) {
      return emitHeadlessFailure("--session-id requires a non-empty session id", json_mode);
    }
  }

  std::string perm_preset = "workspace-write";
  if (permission_mode_opt.has_value()) {
    auto parsed_pm = parsePermissionPresetArg(*permission_mode_opt);
    if (!parsed_pm.has_value()) {
      return emitHeadlessFailure("unknown permission preset: " + *permission_mode_opt, json_mode);
    }
    perm_preset = *parsed_pm;
  }
  const agent::SandboxMode sandbox_mode = agent::sandboxModeForPermissionPreset(perm_preset);

  if (approval_policy_opt.has_value() && !isValidApprovalPolicy(*approval_policy_opt)) {
    return emitHeadlessFailure("invalid approval policy: " + *approval_policy_opt, json_mode);
  }

  std::vector<std::filesystem::path> validated_extra_dirs;
  for (const auto& d : add_dirs) {
    if (d.find('\0') != std::string::npos) {
      return emitHeadlessFailure("--add-dir requires an absolute directory path", json_mode);
    }
    std::filesystem::path dp(utf::utf8ToWide(d));
    if (!dp.is_absolute()) {
      return emitHeadlessFailure("--add-dir requires an absolute directory path: " + d, json_mode);
    }
    validated_extra_dirs.push_back(std::move(dp));
  }

  if (task_words.size() > 1 &&
      std::find(task_words.begin(), task_words.end(), "-") != task_words.end()) {
    return emitHeadlessFailure("`-` must be the only task argument", json_mode);
  }

  std::string task_text;
  if (task_words.empty() || (task_words.size() == 1 && task_words[0] == "-")) {
    if (task_words.empty() && isStdinInteractiveTty()) {
      return emitHeadlessFailure(
          "a task is required, for example: dsh_cli --profile headless \"run the tests\"", json_mode);
    }
    task_text = readAllStdinUtf8();
  } else {
    for (size_t i = 0; i < task_words.size(); ++i) {
      if (i > 0) task_text.push_back(' ');
      task_text.append(task_words[i]);
    }
  }

  std::string trimmed_task = task_text;
  trimmed_task.erase(0, trimmed_task.find_first_not_of(" \t\r\n"));
  if (trimmed_task.empty()) {
    return emitHeadlessFailure(
        "a task is required, for example: dsh_cli --profile headless \"run the tests\"", json_mode);
  }

  const std::filesystem::path cwd_path = std::filesystem::current_path();
  const std::string cwd_utf8 = canonicalizeCwdUtf8(cwd_path);

  HeadlessRuntimeContext rt;
  if (auto br = rt.boot(cwd_path, sandbox_mode); !br) {
    return emitHeadlessFailure(br.error().message, json_mode);
  }
  // 单次 headless CLI 仅加载已有任务供工具读写，不启动后台定时轮询避免误触发桌面端任务
  rt.schedule_svc->loadFromDisk("default", false);
  for (const auto& extra_dir : validated_extra_dirs) {
    rt.worlds->addAdditionalWritableRoot(extra_dir);
  }

  const std::string provider = provider_override.empty() ? rt.cfg.default_provider : provider_override;
  const std::string model = model_override.empty() ? rt.cfg.default_model : model_override;
  const std::string effort = effort_override.empty() ? rt.cfg.default_reasoning_effort : effort_override;
  if (!rt.providers->find(provider)) {
    return emitHeadlessFailure("provider not found: " + provider, json_mode);
  }

  agent::AgentOptions opts;
  opts.selection.provider = provider;
  opts.selection.model = model;
  opts.selection.reasoning_effort = effort;
  if (auto mdef = rt.providers->findModelDefinition(provider, model)) {
    opts.selection.max_tokens = mdef->max_tokens;
  }
  if (rt.cfg.auto_compact_tokens > 0) {
    opts.context_gov.auto_compact_trigger_tokens = rt.cfg.auto_compact_tokens;
  }
  agent::applyCompactionBasicConfig(opts.context_gov, rt.cfg.compaction_basic, rt.cfg.compaction_basic_valid,
                                    rt.cfg.compaction_basic_error);
  opts.workspace_root = cwd_utf8;
  opts.workspace_registry = rt.workspace_registry;
  opts.ui_locale = rt.cfg.language;
  opts.disable_progress_updates = rt.cfg.progress_updates_disabled;
  opts.include_harness_identity = rt.cfg.include_harness_identity;
  opts.include_runtime_context = rt.cfg.include_runtime_context;
  if (!session_id_opt.has_value()) {
    opts.permission_preset = perm_preset;
    opts.sandbox_mode = sandbox_mode;
    opts.approval_policy = agent::approvalPolicyForPermissionPreset(perm_preset);
  } else {
    opts.permission_preset.clear();
    opts.sandbox_mode = agent::SandboxMode::WorkspaceWrite;
    opts.approval_policy = "on-request";
  }
  agent::AgentPresetRegistry::shared().reloadUserPresets(rt.home);
  if (!preset_override.empty()) {
    auto found = agent::AgentPresetRegistry::shared().find(preset_override);
    if (!found.has_value() || found->isBroken()) {
      return emitHeadlessFailure("invalid preset: " + preset_override, json_mode);
    }
    opts.preset = found->id;
  } else if (!session_id_opt.has_value()) {
    // 新建无头会话尊重配置的默认 Agent 预设
    opts.preset = agent::AgentPresetRegistry::shared().resolveEffectiveDefault(
        rt.cfg.default_agent_preset, /*coding_tools_visible=*/true, rt.cfg.legacy_enabled.value_or(false),
        rt.cfg.deployment_agent_preset, rt.cfg.chat_enabled.value_or(false));
  }
  if (max_steps_override > 0) {
    opts.max_steps_per_turn = max_steps_override;
  }

  std::shared_ptr<agent::AgentLoop> loop;
  if (session_id_opt.has_value()) {
    const std::string& sid = *session_id_opt;
    (void)rt.session_mgr->refreshSummaries();
    auto known_hdr = rt.session_mgr->findKnownHeader(sid);
    auto log_path = rt.session_mgr->findKnownLogPath(sid);
    if (!known_hdr.has_value() || !log_path.has_value()) {
      return emitHeadlessFailure(
          "session \"" + sid + "\" does not exist; omit --session-id to start a new Session",
          json_mode);
    }
    if (known_hdr->origin.has_value() && *known_hdr->origin == "subagent") {
      return emitHeadlessFailure(
          "session \"" + sid + "\" is a subagent session and cannot be driven directly",
          json_mode);
    }
    if (!known_hdr->cwd.has_value() || !sameDirectoryCanonical(*known_hdr->cwd, cwd_utf8)) {
      return emitHeadlessFailure(
          "session \"" + sid + "\" was recorded in \"" +
              known_hdr->cwd.value_or("") + "\", not \"" + cwd_utf8 + "\"",
          json_mode);
    }
    if (approval_policy_opt.has_value() && *approval_policy_opt == "never") {
      opts.approval_policy = "never";
      opts.pin_approval_never = true;
    }
    auto attached = rt.session_mgr->attachForWrite(*log_path, opts);
    if (!attached) {
      const bool lease_busy = attached.error().code.find("LOCK") != std::string::npos ||
                              attached.error().code.find("LEASE") != std::string::npos ||
                              attached.error().code.find("BUSY") != std::string::npos;
      return emitHeadlessFailure(attached.error().message, json_mode,
                                 lease_busy ? kExitLeaseBusy : 1);
    }
    loop = attached.value();
    loop->setModelSelection(opts.selection);
    if (permission_mode_opt.has_value()) {
      loop->setPermissionPreset(perm_preset);
    }
    if (approval_policy_opt.has_value()) {
      loop->setApprovalPolicy(*approval_policy_opt);
    }
  } else {
    compat::SessionHeader hdr;
    hdr.id = "session-" + crypto::randomUuidV4();
    hdr.created_at_ms = nowEpochMs();
    hdr.cwd = cwd_utf8;
    if (!opts.preset.empty()) hdr.agent_preset = opts.preset;
    if (approval_policy_opt.has_value()) {
      opts.approval_policy = *approval_policy_opt;
    }
    // 无头模式显式锁死审批策略为 never，与交互式完全权限档位解耦
    if (opts.approval_policy == "never") {
      opts.pin_approval_never = true;
    }
    const std::string wire_policy =
        (opts.approval_policy == "never" || perm_preset == "danger-full-access") ? "never" : "ask";
    std::vector<compat::SessionEvent> seed = {
        {"permission/preset", 0, hdr.created_at_ms, {{"preset", perm_preset}}},
        {"sandbox/mode", 1, hdr.created_at_ms, {{"mode", std::string(agent::sandboxModeName(sandbox_mode))}}},
        {"approval/policy", 2, hdr.created_at_ms, {{"policy", wire_policy}}},
    };
    auto created = rt.session_mgr->createAndAttach(hdr, opts, seed);
    if (!created) {
      return emitHeadlessFailure(created.error().message, json_mode);
    }
    loop = created.value();
  }

  // 无头直驱审批策略：需人工确认的操作明确拒绝而非挂死 stdin
  loop->setApprovalCallback([](const agent::ToolPreExecuteContext& pre,
                               std::string& deny_reason) -> bool {
    if (!pre.is_mutating && pre.decision != agent::ApprovalDecision::AskUser) return true;
    if (pre.decision == agent::ApprovalDecision::Allow) return true;
    deny_reason =
        "Interactive approval unavailable in non-interactive headless run (use --permission-mode danger-full-access if safe)";
    return false;
  });

  const std::string active_session_id = loop->sessionId();
  const size_t first_seq = static_cast<size_t>(loop->nextSeq());

  struct JsonEvGuard {
    std::mutex mu;
    bool alive = true;
  };
  auto json_ev_guard = std::make_shared<JsonEvGuard>();
  StepUsageAccumulator step_usage;
  Subscription json_ev_sub;
  uint64_t reasoning_sub_id = 0;
  std::mutex reasoning_mu;
  bool reasoning_open = false;
  bool reasoning_ends_nl = true;

  auto closeReasoningLine = [&]() {
    std::scoped_lock rlk(reasoning_mu);
    if (!reasoning_open) return;
    if (!reasoning_ends_nl) std::cerr << '\n';
    reasoning_open = false;
    reasoning_ends_nl = true;
  };

  if (json_mode) {
    // 首帧固定输出开场 session 事件
    std::cout << formatBoundedNdjsonLine({
                     {"type", "session"},
                     {"sessionId", active_session_id},
                     {"cwd", cwd_utf8},
                 })
              << '\n'
              << std::flush;

    json_ev_sub = rt.bus->subscribe<agent::SessionEventNotice>(
        [&, json_ev_guard](const agent::SessionEventNotice& notice) {
          std::scoped_lock lk(json_ev_guard->mu);
          if (!json_ev_guard->alive || notice.session.session_id != active_session_id) return;
          const auto& ev = notice.event;
          auto emitBounded = [](const nlohmann::json& obj) {
            std::cout << formatBoundedNdjsonLine(obj) << '\n' << std::flush;
          };

          if (ev.type == "turn/start") {
            emitBounded({{"type", "status"}, {"phase", "turn_start"}, {"turn", ev.data.value("turn", 0)}});
          } else if (ev.type == "step/start") {
            emitBounded({
                {"type", "status"},
                {"phase", "step_start"},
                {"turn", ev.data.value("turn", 0)},
                {"step", ev.data.value("step", 0)},
            });
          } else if (ev.type == "assistant/attempt") {
            step_usage.addSample(extractStreamUsage(ev.data));
          } else if (ev.type == "assistant/message") {
            step_usage.addSample(extractStreamUsage(ev.data));
            if (ev.data.contains("message") && ev.data["message"].contains("content") &&
                ev.data["message"]["content"].is_array()) {
              for (const auto& blk : ev.data["message"]["content"]) {
                if (!blk.is_object()) continue;
                const std::string bt = blk.value("type", "");
                if (bt == "reasoning") {
                  emitBounded({{"type", "thinking"}, {"text", blk.value("text", "")}});
                } else if (bt == "text") {
                  emitBounded({{"type", "text"}, {"text", blk.value("text", "")}});
                }
              }
            }
          } else if (ev.type == "step/end") {
            nlohmann::json st = {
                {"type", "status"},
                {"phase", "step_end"},
                {"turn", ev.data.value("turn", 0)},
                {"step", ev.data.value("step", 0)},
            };
            if (auto u = step_usage.toJsonIfComplete(); u.has_value()) {
              st["usage"] = std::move(*u);
            }
            step_usage.reset();
            emitBounded(st);
          } else if (ev.type == "turn/end") {
            emitBounded({
                {"type", "status"},
                {"phase", "turn_end"},
                {"turn", ev.data.value("turn", 0)},
                {"reason", ev.data.value("reason", nlohmann::json(nullptr))},
            });
          } else if (ev.type == "tool/call") {
            emitBounded({
                {"type", "tool_call"},
                {"callId", ev.data.value("callId", "")},
                {"tool", ev.data.value("name", "")},
                {"input", parseToolArgsForProjection(ev.data.value("arguments", ""))},
            });
          } else if (ev.type == "tool/result") {
            if (!std::holds_alternative<bool>(ev.surface_op)) return;
            const auto& msg = ev.data.value("message", nlohmann::json::object());
            std::string joined_res;
            if (msg.contains("content") && msg["content"].is_array()) {
              for (const auto& blk : msg["content"]) {
                if (blk.is_object() && blk.value("type", "") == "text") {
                  joined_res.append(blk.value("text", ""));
                }
              }
            }
            nlohmann::json tr = {
                {"type", "tool_result"},
                {"callId", msg.value("toolCallId", "")},
                {"status", msg.value("isError", false) ? "error" : "completed"},
                {"result", std::move(joined_res)},
            };
            if (ev.data.contains("error")) tr["error"] = ev.data["error"];
            emitBounded(tr);
          }
        });
  } else {
    reasoning_sub_id = loop->subscribeStream([&](const agent::StreamUpdate& u) {
      if (u.kind == agent::StreamUpdate::Kind::ReasoningDelta) {
        if (u.text.empty()) return;
        std::scoped_lock rlk(reasoning_mu);
        if (!reasoning_open) {
          std::cerr << "dsh: reasoning:\n";
          reasoning_open = true;
        }
        std::cerr << u.text << std::flush;
        reasoning_ends_nl = (!u.text.empty() && u.text.back() == '\n');
      } else {
        closeReasoningLine();
      }
    });
  }

  // 支持无头模式 /compact 手动压缩历史上下文
  if (trimmed_task == "/compact" || trimmed_task.starts_with("/compact ")) {
    auto cmp = loop->compactHistory();
    if (reasoning_sub_id != 0) {
      loop->unsubscribeStream(reasoning_sub_id);
      closeReasoningLine();
    }
    {
      std::scoped_lock lk(json_ev_guard->mu);
      json_ev_guard->alive = false;
    }
    json_ev_sub.reset();
    if (!cmp) {
      loop.reset();
      rt.shutdown();
      return emitHeadlessFailure(cmp.error().message, json_mode);
    }
    const std::string done_msg = "Session context compacted successfully.";
    loop.reset();
    rt.shutdown();
    if (json_mode) {
      std::cout << nlohmann::json{{"type", "final"}, {"sessionId", active_session_id},
                                  {"reason", {{"kind", "completed"}}}, {"text", done_msg}}
                       .dump()
                << '\n'
                << std::flush;
    } else {
      std::cout << done_msg << '\n' << std::flush;
    }
    return 0;
  }

  // 展开无头提示词中的 dsh-session:// 跨会话上下文引用
  if (rt.session_store && task_text.find("dsh-session://") != std::string::npos) {
    const std::string ref_xml = agent::buildSessionReferenceContextXml(*rt.session_store, task_text, cwd_utf8);
    if (!ref_xml.empty()) {
      task_text = ref_xml + "\n" + task_text;
    }
  }

  // 首轮对话前有界等待已启用 MCP 服务器完成首次连接，避免工具清单缺漏
  if (auto mcp_mgr = rt.plugin_mgr ? rt.plugin_mgr->services().get<plugin::McpManagerService>() : nullptr) {
    (void)mcp_mgr->whenSettled({}, 10'000);
  }

  (void)loop->enqueueMessage(task_text, agent::InboxTarget::NextTurn);
  auto run_res = loop->runPendingTurns();
  if (reasoning_sub_id != 0) {
    loop->unsubscribeStream(reasoning_sub_id);
    closeReasoningLine();
  }
  {
    std::scoped_lock lk(json_ev_guard->mu);
    json_ev_guard->alive = false;
  }
  json_ev_sub.reset();
  exec::ObservedFileTracker::shared().clearSession(active_session_id);

  if (!run_res) {
    loop.reset();
    rt.shutdown();
    return emitHeadlessFailure(run_res.error().message, json_mode);
  }

  // 仅拉取本轮新增区间 [first_seq, nextSeq) 提取最终回答与终态原因，避免续聊大会话时全量回读历史
  const auto tail_res = loop->tryEventsSnapshotFromSeq(static_cast<compat::SessionSeq>(first_seq));
  loop.reset();
  rt.shutdown();
  if (!tail_res) {
    return emitHeadlessFailure(tail_res.error().message, json_mode);
  }
  bool turn_started = false;
  std::string final_answer;
  nlohmann::json final_reason = nullptr;
  for (const auto& ev : tail_res.value()) {
    if (ev.type == "turn/start") {
      turn_started = true;
      final_reason = nullptr;
      continue;
    }
    if (!turn_started) continue;
    if (ev.type == "assistant/message" && ev.data.contains("message") &&
        ev.data["message"].contains("content") && ev.data["message"]["content"].is_array()) {
      std::string joined;
      for (const auto& blk : ev.data["message"]["content"]) {
        if (blk.is_object() && blk.value("type", "") == "text") {
          joined.append(blk.value("text", ""));
        }
      }
      if (!joined.empty()) final_answer = std::move(joined);
    }
    if (ev.type == "turn/end" && ev.data.contains("reason")) {
      final_reason = ev.data["reason"];
    }
  }

  if (json_mode) {
    // 终态 final 事件按协议要求全文无损输出，不做 8KB/32KB 截断
    nlohmann::json final_ev = {
        {"type", "final"},
        {"sessionId", active_session_id},
        {"reason", final_reason},
        {"text", final_answer},
    };
    std::cout << final_ev.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace)
              << '\n'
              << std::flush;
  } else {
    std::cout << final_answer << '\n' << std::flush;
  }

  if (final_reason.is_object() && final_reason.value("kind", "") == "error") {
    if (final_reason.contains("error") && final_reason["error"].is_object()) {
      std::cerr << "dsh: " << final_reason["error"].value("code", "ERROR") << ": "
                << final_reason["error"].value("message", "") << '\n';
    }
  }

  const bool ok = final_reason.is_object() && final_reason.value("kind", "") == "completed";
  return ok ? 0 : 1;
}

}  // namespace dsh::cli
