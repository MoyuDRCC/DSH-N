#include "compat/cordis_profile_loader.h"

#include "base/utf.h"
#include "compat/cordis_yaml_utils.h"
#include "compat/paths.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

namespace dsh::compat {

namespace {

#ifdef _WIN32
constexpr std::string_view kShellSectionId = "pwsh-sandbox";
#else
constexpr std::string_view kShellSectionId = "bash-sandbox";
#endif

using yaml::splitKeyValue;
using yaml::trim;
using yaml::unquote;

int reasoningEffortRank(std::string_view k) noexcept {
  if (k == "off") return 0;
  if (k == "minimal") return 1;
  if (k == "low") return 2;
  if (k == "medium") return 3;
  if (k == "high") return 4;
  if (k == "xhigh") return 5;
  if (k == "max") return 6;
  return 100;
}

void sortReasoningEfforts(std::vector<std::pair<std::string, std::string>>& efforts) {
  std::stable_sort(efforts.begin(), efforts.end(), [](const auto& a, const auto& b) {
    return reasoningEffortRank(a.first) < reasoningEffortRank(b.first);
  });
}

int64_t parseInt64Or(std::string_view s, int64_t fallback) {
  if (s.empty()) return fallback;
  char* end = nullptr;
  const long long v = std::strtoll(std::string(s).c_str(), &end, 10);
  if (!end || *end != '\0') return fallback;
  return static_cast<int64_t>(v);
}

std::optional<double> parseDoubleOpt(std::string_view s) {
  if (s.empty()) return std::nullopt;
  char* end = nullptr;
  const double v = std::strtod(std::string(s).c_str(), &end);
  if (!end || *end != '\0') return std::nullopt;
  return v;
}

// 将 YAML 标量转换回 JSON，供 standaloneRunCode 的未知 runtime/executor 字段无损回写
nlohmann::json yamlScalarToJson(std::string_view v) {
  if (v == "true") return true;
  if (v == "false") return false;
  if (v == "null" || v == "~") return nullptr;
  const int64_t n = parseInt64Or(v, (std::numeric_limits<int64_t>::min)());
  if (n != (std::numeric_limits<int64_t>::min)()) return n;
  if (const auto d = parseDoubleOpt(v); d.has_value()) return *d;
  return std::string(v);
}

void skipFlowWs(std::string_view& s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
    s.remove_prefix(1);
  }
}

bool parseFlowObject(std::string_view& s, nlohmann::json& out);

bool parseFlowValue(std::string_view& s, nlohmann::json& out) {
  skipFlowWs(s);
  if (s.empty()) return false;
  if (s.front() == '{') return parseFlowObject(s, out);
  size_t i = 0;
  bool in_single = false, in_double = false, escaped = false;
  for (; i < s.size(); ++i) {
    const char c = s[i];
    if (escaped) { escaped = false; continue; }
    if (c == '\\' && in_double) { escaped = true; continue; }
    if (c == '\'' && !in_double) { in_single = !in_single; continue; }
    if (c == '"' && !in_single) { in_double = !in_double; continue; }
    if (!in_single && !in_double && (c == ',' || c == '}' || c == ']')) break;
  }
  if (in_single || in_double) return false;
  const std::string tok = trim(s.substr(0, i));
  s.remove_prefix(i);
  if (tok.empty() || tok.front() == '[') return false;
  if (tok.front() == '"' || tok.front() == '\'') { out = unquote(tok); return true; }
  if (tok == "true") { out = true; return true; }
  if (tok == "false") { out = false; return true; }
  if (tok == "null" || tok == "~") { out = nullptr; return true; }
  const int64_t n = parseInt64Or(tok, std::numeric_limits<int64_t>::min());
  if (n != std::numeric_limits<int64_t>::min()) { out = n; return true; }
  out = tok;
  return true;
}

bool parseFlowObject(std::string_view& s, nlohmann::json& out) {
  skipFlowWs(s);
  if (s.empty() || s.front() != '{') return false;
  s.remove_prefix(1);
  out = nlohmann::json::object();
  while (true) {
    skipFlowWs(s);
    if (s.empty()) return false;
    if (s.front() == '}') { s.remove_prefix(1); return true; }
    size_t colon = std::string_view::npos;
    bool in_single = false, in_double = false, escaped = false;
    for (size_t i = 0; i < s.size(); ++i) {
      const char c = s[i];
      if (escaped) { escaped = false; continue; }
      if (c == '\\' && in_double) { escaped = true; continue; }
      if (c == '\'' && !in_double) { in_single = !in_single; continue; }
      if (c == '"' && !in_single) { in_double = !in_double; continue; }
      if (!in_single && !in_double && c == ':') { colon = i; break; }
      if (!in_single && !in_double && (c == ',' || c == '}')) break;
    }
    if (colon == std::string_view::npos) return false;
    std::string key = unquote(trim(s.substr(0, colon)));
    if (key.empty()) return false;
    s.remove_prefix(colon + 1);
    nlohmann::json val;
    if (!parseFlowValue(s, val)) return false;
    out[key] = std::move(val);
    skipFlowWs(s);
    if (s.empty()) return false;
    if (s.front() == ',') { s.remove_prefix(1); continue; }
    if (s.front() == '}') { s.remove_prefix(1); return true; }
    return false;
  }
}

// 解析单个 YAML 重试策略块（供 llm-deepseek 与 llm-pi-ai 共用）
struct YamlRetryParseState {
  int root_indent = -1;
  int codes_indent = -1;
  int backoff_indent = -1;

  void reset() {
    root_indent = -1;
    codes_indent = -1;
    backoff_indent = -1;
  }

  bool consumeLine(int indent, const std::string& t, RetryPolicyConfig& out) {
    if (root_indent < 0 || indent <= root_indent) {
      reset();
      return false;
    }
    if (codes_indent >= 0) {
      if (indent >= codes_indent && t.starts_with("- ")) {
        std::string code = unquote(std::string_view(t).substr(2));
        if (!code.empty()) out.retryable_codes.push_back(std::move(code));
        return true;
      }
      codes_indent = -1;
    }
    if (backoff_indent >= 0) {
      if (indent > backoff_indent) {
        std::string k, v;
        if (splitKeyValue(t, k, v)) {
          if (k == "initialDelayMs") {
            const int64_t val = parseInt64Or(v, -1);
            if (val > 0) out.initial_delay_ms = static_cast<int>(val);
          } else if (k == "maxDelayMs") {
            const int64_t val = parseInt64Or(v, -1);
            if (val > 0) out.max_delay_ms = static_cast<int>(val);
          } else if (k == "jitterRatio") {
            if (auto d = parseDoubleOpt(v)) out.jitter_ratio = *d;
          }
          return true;
        }
      }
      backoff_indent = -1;
    }
    std::string k, v;
    if (splitKeyValue(t, k, v)) {
      if (k == "mode") out.mode = v;
      else if (k == "maxRetries") {
        const int64_t val = parseInt64Or(v, -1);
        if (val >= 0) out.max_retries = static_cast<int>(val);
      } else if (k == "retryableCodes") {
        codes_indent = indent;
        backoff_indent = -1;
      } else if (k == "backoff") {
        backoff_indent = indent;
        codes_indent = -1;
      }
    }
    return true;
  }
};

}  // namespace

void upsertProviderProfile(std::vector<ModelRouteProfile>& list, ModelRouteProfile p) {
  if (p.provider_id.empty()) return;
  const bool name_was_default = p.display_name.empty() || p.display_name == p.provider_id;
  if (p.display_name.empty()) p.display_name = p.provider_id;
  const bool proto_was_empty = p.protocol.empty();
  if (p.protocol.empty()) p.protocol = "openai-completions";
  for (auto& existing : list) {
    if (existing.provider_id == p.provider_id) {
      if (name_was_default && !existing.display_name.empty()) p.display_name = existing.display_name;
      if (proto_was_empty && !existing.protocol.empty()) p.protocol = existing.protocol;
      if (p.base_url.empty() && !existing.base_url.empty()) p.base_url = existing.base_url;
      if (p.api_key_env.empty() && !existing.api_key_env.empty()) p.api_key_env = existing.api_key_env;
      if (p.thinking_format.empty() && !existing.thinking_format.empty()) p.thinking_format = existing.thinking_format;
      if (p.request_image_max_dimension <= 0 && existing.request_image_max_dimension > 0) {
        p.request_image_max_dimension = existing.request_image_max_dimension;
      }

      if (!p.models_overridden && p.models.empty() && !existing.models.empty()) {
        p.models = std::move(existing.models);
        p.models_overridden = existing.models_overridden;
      } else {
        for (auto& next_m : p.models) {
          for (const auto& old_m : existing.models) {
            if (old_m.id != next_m.id) continue;
            if (next_m.context_window <= 0 && old_m.context_window > 0) {
              next_m.context_window = old_m.context_window;
            }
            if (next_m.max_tokens <= 0 && old_m.max_tokens > 0) {
              next_m.max_tokens = old_m.max_tokens;
            }
            if (next_m.input_modalities.empty() && !old_m.input_modalities.empty()) {
              next_m.input_modalities = old_m.input_modalities;
            }
            if (!next_m.reasoning_efforts_specified && !next_m.has_reasoning_efforts &&
                next_m.reasoning_efforts.empty() &&
                (old_m.reasoning_efforts_specified || old_m.has_reasoning_efforts ||
                 !old_m.reasoning_efforts.empty())) {
              next_m.reasoning_efforts_specified = old_m.reasoning_efforts_specified;
              next_m.has_reasoning_efforts = old_m.has_reasoning_efforts;
              next_m.reasoning_efforts = old_m.reasoning_efforts;
            }
            break;
          }
        }
      }
      if (p.retry_policy.isInherited() && !existing.retry_policy.isInherited()) {
        p.retry_policy = existing.retry_policy;
      }
      if (p.compat.prompt_cache_key_mode.empty() && !existing.compat.prompt_cache_key_mode.empty()) {
        p.compat.prompt_cache_key_mode = existing.compat.prompt_cache_key_mode;
      }
      if (!p.compat.requires_non_null_assistant_content.has_value() &&
          existing.compat.requires_non_null_assistant_content.has_value()) {
        p.compat.requires_non_null_assistant_content = existing.compat.requires_non_null_assistant_content;
      }
      if (!p.compat.requires_tools_with_tool_history.has_value() &&
          existing.compat.requires_tools_with_tool_history.has_value()) {
        p.compat.requires_tools_with_tool_history = existing.compat.requires_tools_with_tool_history;
      }
      existing = std::move(p);
      return;
    }
  }
  list.push_back(std::move(p));
}

void mergeCordisProfileFiles(const std::filesystem::path& desktop_patch_path,
                             NativeUiConfig& cfg) {
  std::error_code ec;
  if (desktop_patch_path.empty() ||
      !std::filesystem::is_regular_file(toNativeLongPath(desktop_patch_path), ec) || ec) {
    return;
  }

  std::vector<std::string> raw_lines;
  {
    std::ifstream in(toNativeLongPath(desktop_patch_path), std::ios::binary);
    if (!in.is_open()) return;
    std::string ln;
    while (std::getline(in, ln)) {
      if (!ln.empty() && ln.back() == '\r') ln.pop_back();
      raw_lines.push_back(std::move(ln));
    }
  }
  if (raw_lines.empty()) return;
  // 剥离 Windows 编辑器/PowerShell 可能写入的首行 UTF-8 BOM，避免顶层首个 YAML 项漏解析
  utf::stripUtf8BomInPlace(raw_lines[0]);

  std::string current_top_id;
  int section_config_indent = -1;
  int section_field_indent = -1;

  // subagent-model-selection-settings 与 plugin-market 列表状态
  int allowed_models_indent = -1;
  std::string cur_allowed_prov;
  std::string cur_allowed_mod;
  int default_model_indent = -1;
  std::string cur_default_prov;
  std::string cur_default_mod;
  int market_indexes_indent = -1;
  bool saw_selected_default = false;
  bool saw_cua_win_offer_skill = false;
  bool saw_cua_win_timeout = false;
  // blockSystemInput 以 ui-cua（UI 写入权威）为准；cua-windows 仅作旧配置兼容读取，在 ui-cua 缺省时兜底
  std::optional<bool> ui_cua_block_input;
  std::optional<bool> cua_win_block_input;
  std::string cua_nested_top;
  std::string cua_nested_sub;
  int cua_nested_sub_indent = -1;

  // llm-deepseek 块状态
  int ds_config_indent = -1;
  int ds_field_indent = -1;
  int ds_models_indent = -1;
  int ds_model_item_indent = -1;
  int ds_input_indent = -1;
  ModelDefinition ds_cur_model;
  bool has_ds_model = false;
  YamlRetryParseState ds_retry_state;

  // llm-pi-ai 解析状态机（严格按缩进层级定位字段，自动跳过 headers/modelOverrides 等不支持嵌套块）
  bool in_pi_providers = false;
  int providers_indent = -1;
  int provider_key_indent = -1;
  int provider_field_indent = -1;
  int models_list_indent = -1;
  int model_item_indent = -1;
  int provider_compat_indent = -1;
  int reasoning_indent = -1;
  int input_indent = -1;
  YamlRetryParseState pi_retry_state;
  ModelRouteProfile cur_provider;
  bool has_cur_provider = false;
  ModelDefinition cur_model;
  bool has_cur_model = false;

  auto ensurePluginCfgObj = [&](const std::string& pid) -> nlohmann::json& {
    auto& st = cfg.plugins[pid];
    if (!st.config.is_object()) st.config = nlohmann::json::object();
    return st.config;
  };
  auto flushAllowedModelItem = [&]() {
    if (!cur_allowed_prov.empty() && !cur_allowed_mod.empty()) {
      auto& pcfg = ensurePluginCfgObj("subagent");
      if (!pcfg.contains("allowed_models") || !pcfg["allowed_models"].is_array()) {
        pcfg["allowed_models"] = nlohmann::json::array();
      }
      const std::string combined = cur_allowed_prov + "/" + cur_allowed_mod;
      bool dup = false;
      for (const auto& x : pcfg["allowed_models"]) {
        if (x.is_string() && x.get<std::string>() == combined) {
          dup = true;
          break;
        }
      }
      if (!dup) pcfg["allowed_models"].push_back(combined);
    }
    cur_allowed_prov.clear();
    cur_allowed_mod.clear();
  };
  auto flushDefaultModelItem = [&]() {
    if (!cur_default_prov.empty() && !cur_default_mod.empty()) {
      ensurePluginCfgObj("subagent")["default_model"] = cur_default_prov + "/" + cur_default_mod;
    }
    cur_default_prov.clear();
    cur_default_mod.clear();
  };
  auto flushDsModel = [&]() {
    if (has_ds_model && !ds_cur_model.id.empty()) {
      if (ds_cur_model.name.empty()) ds_cur_model.name = ds_cur_model.id;
      sortReasoningEfforts(ds_cur_model.reasoning_efforts);
      cfg.deepseek_models.push_back(std::move(ds_cur_model));
      cfg.deepseek_models_overridden = true;
    }
    ds_cur_model = ModelDefinition{};
    has_ds_model = false;
    ds_input_indent = -1;
  };
  auto flushModel = [&]() {
    if (has_cur_model && !cur_model.id.empty()) {
      if (cur_model.name.empty()) cur_model.name = cur_model.id;
      sortReasoningEfforts(cur_model.reasoning_efforts);
      cur_provider.models.push_back(std::move(cur_model));
      cur_provider.models_overridden = true;
    }
    cur_model = ModelDefinition{};
    has_cur_model = false;
    reasoning_indent = -1;
    input_indent = -1;
  };
  auto flushProvider = [&]() {
    flushModel();
    pi_retry_state.reset();
    if (has_cur_provider && !cur_provider.provider_id.empty()) {
      upsertProviderProfile(cfg.custom_providers, std::move(cur_provider));
    }
    cur_provider = ModelRouteProfile{};
    has_cur_provider = false;
    provider_field_indent = -1;
    models_list_indent = -1;
    model_item_indent = -1;
    provider_compat_indent = -1;
  };

  for (const std::string& line : raw_lines) {
    int indent = 0;
    while (indent < static_cast<int>(line.size()) && line[static_cast<size_t>(indent)] == ' ') {
      ++indent;
    }
    const std::string t = trim(std::string_view(line).substr(static_cast<size_t>(indent)));
    if (t.empty() || t.front() == '#') continue;
    // 跳过 YAML 中的 !!js 动态表达式（原生运行时不执行 JS loader 表达式）
    if (t.find("!!js") != std::string::npos) continue;

    // 顶层数组项（indent == 0, "- ..."）
    if (indent == 0 && t.starts_with("- ")) {
      flushAllowedModelItem();
      flushDefaultModelItem();
      allowed_models_indent = -1;
      default_model_indent = -1;
      market_indexes_indent = -1;
      flushDsModel();
      ds_config_indent = -1;
      ds_field_indent = -1;
      ds_models_indent = -1;
      ds_model_item_indent = -1;
      ds_retry_state.reset();
      flushProvider();
      in_pi_providers = false;
      providers_indent = -1;
      provider_key_indent = -1;
      current_top_id.clear();
      section_config_indent = -1;
      section_field_indent = -1;
      saw_selected_default = false;
      cua_nested_top.clear();
      cua_nested_sub.clear();
      cua_nested_sub_indent = -1;

      const std::string rest = trim(std::string_view(t).substr(2));
      const bool is_insert_hdr = rest.starts_with("insert:") &&
                                 (trim(std::string_view(rest).substr(7)).empty() ||
                                  trim(std::string_view(rest).substr(7)).front() == '#');
      if (!is_insert_hdr) {
        std::string k, v;
        if (splitKeyValue(rest, k, v) && k == "id") {
          current_top_id = v;
          if (current_top_id == "ui-cua") {
            // 配置中存在 ui-cua 段时预填跨端共享默认值（Windows 默认启用，非 Windows 默认关闭）
            auto& cua_state = cfg.plugins["computer-use"];
            if (!cua_state.enabled.has_value()) cua_state.enabled = kDefaultCuaEnabled;
            auto& cua_cfg = ensurePluginCfgObj("computer-use");
            if (!cua_cfg.contains("block_system_input")) cua_cfg["block_system_input"] = true;
            if (!cua_cfg.contains("block_preview")) cua_cfg["block_preview"] = false;
            if (!cua_cfg.contains("block_animations")) cua_cfg["block_animations"] = false;
          }
        }
      }
      continue;
    }

    // 统一追踪顶层 section 内的 config: 缩进，确保所有共享标量段仅读取直接子键并屏蔽不支持嵌套子块
    if (current_top_id != "llm-deepseek" && current_top_id != "llm-pi-ai") {
      if (indent <= 2 && !t.starts_with("- ")) {
        std::string sk, sv;
        if (splitKeyValue(t, sk, sv)) {
          if (sk == "config") {
            section_config_indent = (sv == "{}") ? -1 : indent;
            section_field_indent = -1;
            continue;
          }
          if (sk == "disabled" && indent == 2) {
            if (current_top_id == "subagent") cfg.plugins["subagent"].enabled = (sv != "true");
            else if (current_top_id == "web") cfg.plugins["web-search"].enabled = (sv != "true");
            else if (current_top_id == "progress-updates") cfg.progress_updates_disabled = (sv == "true");
            continue;
          }
        }
        continue;
      }
      if (section_config_indent < 0 || indent <= section_config_indent) {
        continue;
      }
      if (section_field_indent < 0) section_field_indent = indent;
    }

    if (current_top_id == "agent-default-model") {
      if (indent != section_field_indent) continue;
      std::string k, v;
      if (splitKeyValue(t, k, v)) {
        if (k == "provider" && !v.empty()) cfg.default_provider = v;
        else if (k == "model" && !v.empty()) cfg.default_model = v;
        else if (k == "reasoningEffort" && !v.empty()) cfg.default_reasoning_effort = v;
      }
      continue;
    }

    if (current_top_id == "permission" || current_top_id == "sandbox-policy") {
      if (indent != section_field_indent) continue;
      std::string k, v;
      if (splitKeyValue(t, k, v)) {
        // permission-presets 禁止将 auto 作为全局 defaultPreset
        if ((k == "defaultPreset" || k == "mode") &&
            (v == "read-only" || v == "workspace-write" || v == "danger-full-access")) {
          cfg.default_permission_mode = v;
        }
      }
      continue;
    }

    if (current_top_id == "agent-preset-registry") {
      if (indent != section_field_indent) continue;
      std::string k, v;
      if (splitKeyValue(t, k, v) && !v.empty()) {
        if (k == "selectedDefault") {
          cfg.default_agent_preset = (v == "creator") ? "cordis" : v;
          saw_selected_default = true;
        } else if ((k == "default" || k == "defaultPreset") && !saw_selected_default) {
          cfg.default_agent_preset = (v == "creator") ? "cordis" : v;
        }
      }
      continue;
    }

    if (current_top_id == "ui-settings") {
      if (indent != section_field_indent) continue;
      std::string k, v;
      if (splitKeyValue(t, k, v) && k == "enabled" && (v == "true" || v == "false")) {
        cfg.show_code_work_view = (v == "true");
      }
      continue;
    }

    if (current_top_id == "ui-conversation") {
      if (indent != section_field_indent) continue;
      std::string k, v;
      if (splitKeyValue(t, k, v) && k == "busyEnter" && (v == "queue" || v == "steer")) {
        cfg.busy_enter_behavior = v;
      }
      continue;
    }

    if (current_top_id == "locale" || current_top_id == "ui-locale") {
      if (indent != section_field_indent) continue;
      std::string k, v;
      if (splitKeyValue(t, k, v) && k == "preference" && !v.empty() && v != "null" && v != "~") {
        if (v == "en" || v.starts_with("en-")) cfg.language = "en-US";
        else if (v == "zh" || v.starts_with("zh-")) cfg.language = "zh-CN";
        else cfg.language = v;
      }
      continue;
    }

    if (current_top_id == "ui-chat") {
      if (indent != section_field_indent) continue;
      std::string k, v;
      if (splitKeyValue(t, k, v)) {
        if (k == "transcriptView") {
          if (v == "compact" || v == "standard" || v == "detailed" || v == "verbose") {
            cfg.step_display_mode = v;
          } else if (v == "normal" || v == "expanded") {
            cfg.step_display_mode = "detailed";
          } else if (v.empty() || v == "null" || v == "~") {
            cfg.step_display_mode = "standard";
          }
        } else if (k == "performanceUsage") {
          cfg.show_usage_stats = (v != "compact");
        } else if (k == "collapseTiming") {
          if (v == "next-input" || v == "next_input") cfg.step_collapse_timing = "next_input";
          else if (v == "completion" || v == "after-turn" || v == "after_turn") cfg.step_collapse_timing = "after_turn";
        } else if (k == "foldedReplies") {
          if (v == "final" || v == "final-only" || v == "final_only") cfg.folded_replies = "final_only";
          else if (v == "all") cfg.folded_replies = "all";
        } else if (k == "linkOpening") {
          if (v == "sidebar" || v == "new-tab") cfg.link_opening = v;
        }
      }
      continue;
    }

    if (current_top_id == "ui-theme") {
      if (indent != section_field_indent) continue;
      std::string k, v;
      if (splitKeyValue(t, k, v)) {
        if (k == "preference" && (v == "light" || v == "dark" || v == "system")) {
          cfg.theme_preference = v;
          if (v == "light") cfg.dark_theme = false;
          else if (v == "dark") cfg.dark_theme = true;
        } else if (k == "fontSize") {
          const int64_t fs = parseInt64Or(v, -1);
          if (fs >= 10 && fs <= 22) cfg.font_size = std::to_string(fs);
        } else if (k == "codeFontSize") {
          const int64_t fs = parseInt64Or(v, -1);
          if (fs >= 10 && fs <= 16) cfg.code_font_size = static_cast<int>(fs);
        } else if (k == "terminalFontSize") {
          const int64_t fs = parseInt64Or(v, -1);
          if (fs >= 10 && fs <= 20) cfg.terminal_font_size = static_cast<int>(fs);
        } else if (k == "textFontFamily") {
          cfg.text_font_family = v;
        } else if (k == "codeFontFamily") {
          cfg.code_font_family = v;
        } else if (k == "terminalFontFamily") {
          cfg.terminal_font_family = v;
        }
      }
      continue;
    }

    if (current_top_id == "action-cards") {
      if (indent != section_field_indent) continue;
      std::string k, v;
      if (splitKeyValue(t, k, v) && k == "enabled") {
        cfg.action_cards_enabled = (v == "true");
      }
      continue;
    }

    if (current_top_id == "session-log-deepseek") {
      if (indent != section_field_indent) continue;
      std::string k, v;
      if (splitKeyValue(t, k, v) && k == "enabled") {
        cfg.session_log_upload_enabled = (v == "true");
      }
      continue;
    }

    if (current_top_id == "subagent") {
      if (indent != section_field_indent) continue;
      std::string k, v;
      if (splitKeyValue(t, k, v)) {
        if (k == "maxActiveSubagents") {
          const int64_t val = parseInt64Or(v, -1);
          if (val >= 1) ensurePluginCfgObj("subagent")["max_active"] = static_cast<int>(val);
        } else if (k == "maxDepth") {
          const int64_t val = parseInt64Or(v, -1);
          if (val >= 0) {
            cfg.max_subagent_depth = static_cast<int>(val);
            ensurePluginCfgObj("subagent")["max_depth"] = static_cast<int>(val);
          }
        }
      }
      continue;
    }

    if (current_top_id == "subagent-model-selection-settings") {
      if (default_model_indent >= 0 && indent > default_model_indent) {
        std::string k, v;
        if (splitKeyValue(t, k, v)) {
          if (k == "provider") cur_default_prov = v;
          else if (k == "model") cur_default_mod = v;
        }
        continue;
      }
      flushDefaultModelItem();
      default_model_indent = -1;

      if (allowed_models_indent >= 0 &&
          (indent > allowed_models_indent || (indent == allowed_models_indent && t.starts_with("- ")))) {
        if (t.starts_with("- ")) {
          flushAllowedModelItem();
          std::string k, v;
          if (splitKeyValue(trim(std::string_view(t).substr(2)), k, v)) {
            if (k == "provider") cur_allowed_prov = v;
            else if (k == "model") cur_allowed_mod = v;
          }
          continue;
        }
        std::string k, v;
        if (splitKeyValue(t, k, v)) {
          if (k == "provider") cur_allowed_prov = v;
          else if (k == "model") cur_allowed_mod = v;
        }
        continue;
      }
      flushAllowedModelItem();
      allowed_models_indent = -1;
      if (indent != section_field_indent) continue;
      std::string k, v;
      if (splitKeyValue(t, k, v)) {
        if (k == "enabled") {
          ensurePluginCfgObj("subagent")["allow_model_selection"] = (v == "true");
        } else if (k == "allowedModels") {
          ensurePluginCfgObj("subagent")["allowed_models"] = nlohmann::json::array();
          if (v != "[]") allowed_models_indent = indent;
        } else if (k == "defaultModel") {
          if (v.empty()) {
            default_model_indent = indent;
          } else if (v == "null" || v == "~") {
            ensurePluginCfgObj("subagent").erase("default_model");
          }
        }
      }
      continue;
    }

    if (current_top_id == "web" || current_top_id == "web-deepseek-api" ||
        current_top_id == "web-search-deepseek") {
      if (indent != section_field_indent) continue;
      std::string k, v;
      if (!splitKeyValue(t, k, v)) continue;
      auto& wcfg = ensurePluginCfgObj("web-search");
      if (current_top_id == "web") {
        if (!v.empty() && v != "null" && v != "~") {
          if (k == "searchProvider") wcfg["search_provider"] = v;
          else if (k == "fetchProvider") wcfg["fetch_provider"] = v;
        }
      } else if (current_top_id == "web-deepseek-api") {
        if (k == "count") {
          if (const int64_t val = parseInt64Or(v, -1); val >= 1) wcfg["result_count"] = static_cast<int>(val);
        } else if (k == "searchBilling" && (v == "auto" || v == "account" || v == "api-key")) {
          wcfg["search_billing"] = v;
        } else if (k == "fetchBilling" && (v == "auto" || v == "account" || v == "api-key")) {
          wcfg["fetch_billing"] = v;
        } else if (k == "searchApiKeyEnv" && !v.empty()) {
          wcfg["search_api_key_ref"] = v;
        } else if (k == "searchBaseURL" && !v.empty()) {
          wcfg["search_base_url"] = v;
        } else if (k == "fetchApiKeyEnv" && !v.empty()) {
          wcfg["fetch_api_key_ref"] = v;
        } else if (k == "fetchBaseURL" && !v.empty()) {
          wcfg["fetch_base_url"] = v;
        }
      } else {
        if (k == "baseURL" && !v.empty()) wcfg["base_url"] = v;
        else if (k == "apiKeyEnv" && !v.empty()) wcfg["api_key_ref"] = v;
        else if (k == "maxUses") {
          if (const int64_t val = parseInt64Or(v, -1); val >= 1) wcfg["max_uses"] = static_cast<int>(val);
        }
      }
      continue;
    }

    if (current_top_id == "agent-loop" || current_top_id == kShellSectionId ||
        current_top_id == "timeline-experimental") {
      if (indent != section_field_indent) continue;
      std::string k, v;
      if (!splitKeyValue(t, k, v)) continue;
      if (current_top_id == "agent-loop") {
        if (k == "maxParallelToolCalls") {
          if (const int64_t val = parseInt64Or(v, -1); val >= 1) {
            ensurePluginCfgObj("agent-loop")["max_parallel"] = static_cast<int>(val);
          }
        }
      } else if (current_top_id == kShellSectionId) {
        if (k == "timeoutMs") {
          if (const int64_t val = parseInt64Or(v, -1); val > 0) ensurePluginCfgObj("shell")["timeout_ms"] = val;
        } else if (k == "maxOutputBytes") {
          if (const int64_t val = parseInt64Or(v, -1); val > 0) ensurePluginCfgObj("shell")["max_output_bytes"] = val;
        }
      } else {
        auto& tcfg = ensurePluginCfgObj("timeline");
        if (k == "language" && !v.empty() && v != "null" && v != "~") tcfg["language"] = v;
        else if (k == "progressDecimals") {
          if (const int64_t val = parseInt64Or(v, -1); val >= 0 && val <= 3) tcfg["progress_decimals"] = static_cast<int>(val);
        } else if (k == "segmentedProgress" && (v == "true" || v == "false")) tcfg["segmented_progress"] = (v == "true");
        else if (k == "allowTodo" && (v == "true" || v == "false")) tcfg["replace_todo"] = (v != "true");
        else if (k == "autoOpenSidebar" && (v == "true" || v == "false")) tcfg["auto_open_sidebar"] = (v == "true");
        else if (k == "reminderIterations") {
          if (const int64_t val = parseInt64Or(v, -1); val >= 1) tcfg["reminder_iterations"] = val;
        } else if (k == "reportsEnabled" && (v == "true" || v == "false")) tcfg["reports_enabled"] = (v == "true");
      }
      continue;
    }

    if (current_top_id == "cot-translation") {
      if (indent != section_field_indent) continue;
      std::string k, v;
      if (splitKeyValue(t, k, v)) {
        if (k == "provider" && !v.empty()) {
          ensurePluginCfgObj("cot-translation")["provider"] = v;
        } else if (k == "targetLanguage" && !v.empty()) {
          auto& ccfg = ensurePluginCfgObj("cot-translation");
          if (v == "zh") ccfg["target_language"] = "zh-CN";
          else if (v == "en-US") ccfg["target_language"] = "en";
          else ccfg["target_language"] = v;
        }
      }
      continue;
    }

    if (current_top_id == "cua-windows") {
      std::string k, v;
      // inputGap / standaloneRunCode 是上游唯一的嵌套配置块；逐层读取直接子对象与标量字段
      if (indent > section_field_indent && !cua_nested_top.empty()) {
        if (!splitKeyValue(t, k, v)) continue;
        auto& cua_cfg = ensurePluginCfgObj("computer-use");
        if (cua_nested_top == "inputGap") {
          if (cua_nested_sub.empty() || indent <= cua_nested_sub_indent) {
            if (k == "show" || k == "activate" || k == "useSystemInput") {
              auto& gap_cfg = cua_cfg["inputGap"];
              if (!gap_cfg.is_object()) gap_cfg = nlohmann::json::object();
              if (k == "show" && v == "off") {
                gap_cfg["show"] = "off";
                cua_nested_sub.clear();
                cua_nested_sub_indent = -1;
              } else if (v.empty()) {
                if (!gap_cfg[k].is_object()) gap_cfg[k] = nlohmann::json::object();
                cua_nested_sub = k;
                cua_nested_sub_indent = indent;
              }
            }
          } else {
            auto& gap_cfg = cua_cfg["inputGap"][cua_nested_sub];
            if (k == "quietForMs" || k == "maxWaitMs") {
              if (const int64_t n = parseInt64Or(v, -1); n >= 1) gap_cfg[k] = n;
            } else if (k == "events" && (v == "keyboard" || v == "all")) {
              gap_cfg[k] = v;
            }
          }
        } else if (cua_nested_top == "standaloneRunCode") {
          if (cua_nested_sub.empty() || indent <= cua_nested_sub_indent) {
            if ((k == "runtime" || k == "executor") && v.empty()) {
              auto& sc = cua_cfg["standaloneRunCode"];
              if (!sc.is_object()) sc = nlohmann::json::object();
              if (!sc[k].is_object()) sc[k] = nlohmann::json::object();
              cua_nested_sub = k;
              cua_nested_sub_indent = indent;
            }
          } else if (k == "timeoutMs" || k == "maxTimeoutMs" || k == "maxOutputBytes" ||
                     k == "maxSubCallsPerMinute" || k == "maxParallelSubCalls") {
            if (const int64_t n = parseInt64Or(v, -1); n >= 1) {
              cua_cfg["standaloneRunCode"][cua_nested_sub][k] = n;
            }
          } else if (indent == cua_nested_sub_indent + 2 && !v.empty() && v.front() != '{' && v.front() != '[' &&
                     v.front() != '|' && v.front() != '>') {
            // 未知直接子标量原样保留，避免详情页保存时丢失上游 Node runtime 的其他设置
            cua_cfg["standaloneRunCode"][cua_nested_sub][k] = yamlScalarToJson(v);
          }
        } else if (cua_nested_top == "screenshotTarget") {
          if (k == "longEdge" || k == "maxBytes") {
            if (const int64_t n = parseInt64Or(v, -1); n >= 1) {
              auto& target = cua_cfg["screenshotTarget"];
              if (!target.is_object()) target = nlohmann::json::object();
              target[k] = n;
            }
          }
        }
        continue;
      }
      if (indent != section_field_indent) continue;
      cua_nested_top.clear();
      cua_nested_sub.clear();
      cua_nested_sub_indent = -1;
      if (splitKeyValue(t, k, v)) {
        if (k == "offerSkill" && (v == "true" || v == "false")) {
          ensurePluginCfgObj("computer-use")["offer_skill"] = (v == "true");
          saw_cua_win_offer_skill = true;
        } else if (k == "approvalTimeoutMs") {
          if (v == "false") {
            ensurePluginCfgObj("computer-use")["approval_timeout_ms"] = 0;
            saw_cua_win_timeout = true;
          } else {
            const int64_t ms = parseInt64Or(v, -1);
            if (ms >= 0) {
              ensurePluginCfgObj("computer-use")["approval_timeout_ms"] = ms;
              saw_cua_win_timeout = true;
            }
          }
        } else if (k == "blockSystemInput" && (v == "true" || v == "false")) {
          cua_win_block_input = (v == "true");
        } else if (k == "requireSystemInputApproval" && (v == "true" || v == "false")) {
          ensurePluginCfgObj("computer-use")["requireSystemInputApproval"] = (v == "true");
        } else if (k == "agentPreset") {
          auto& cua_cfg = ensurePluginCfgObj("computer-use");
          if (v == "false") cua_cfg["agentPreset"] = false;
          else if (!v.empty()) cua_cfg["agentPreset"] = v;
        } else if (k == "recentActivityWindowMs") {
          auto& cua_cfg = ensurePluginCfgObj("computer-use");
          if (v == "off") cua_cfg["recentActivityWindowMs"] = "off";
          else if (const int64_t n = parseInt64Or(v, -1); n >= 1) cua_cfg["recentActivityWindowMs"] = n;
        } else if (k == "maxAppMatches" || k == "timeoutMs" || k == "maxElements" || k == "maxDepth" ||
                   k == "maxClickHoldMs" || k == "dragDurationMs" || k == "dragSteps" || k == "maxClipboardBytes") {
          if (const int64_t n = parseInt64Or(v, -1); n >= 0) {
            // UI/manifest 与旧配置用 snake 的键统一落 snake；其余新键用上游 camel
            const std::string key = k == "maxElements" ? "max_elements" : (k == "maxDepth" ? "max_depth" : k);
            ensurePluginCfgObj("computer-use")[key] = n;
          }
        } else if ((k == "inputGap" || k == "standaloneRunCode" || k == "screenshotTarget") && !v.empty()) {
          // YAML flow-style 单行映射（上游合法写法），如 inputGap: { show: { quietForMs: 100 } }
          std::string_view flow(v);
          nlohmann::json obj;
          if (flow.front() == '{' && parseFlowObject(flow, obj)) ensurePluginCfgObj("computer-use")[k] = std::move(obj);
        } else if ((k == "inputGap" || k == "standaloneRunCode" || k == "screenshotTarget") && v.empty()) {
          cua_nested_top = k;
        }
      }
      continue;
    }

    if (current_top_id == "ui-cua") {
      if (indent != section_field_indent) continue;
      std::string k, v;
      if (splitKeyValue(t, k, v)) {
        if (k == "enabled" && (v == "true" || v == "false")) {
          cfg.plugins["computer-use"].enabled = (v == "true");
        } else if (k == "blockSystemInput" && (v == "true" || v == "false")) {
          ui_cua_block_input = (v == "true");
        } else if (k == "blockPreview" && (v == "true" || v == "false")) {
          ensurePluginCfgObj("computer-use")["block_preview"] = (v == "true");
        } else if (k == "blockAnimations" && (v == "true" || v == "false")) {
          ensurePluginCfgObj("computer-use")["block_animations"] = (v == "true");
        } else if (!saw_cua_win_offer_skill && k == "offerSkill" && (v == "true" || v == "false")) {
          ensurePluginCfgObj("computer-use")["offer_skill"] = (v == "true");
        } else if (!saw_cua_win_timeout && k == "approvalTimeoutMs") {
          if (v == "false") {
            ensurePluginCfgObj("computer-use")["approval_timeout_ms"] = 0;
          } else {
            const int64_t ms = parseInt64Or(v, -1);
            if (ms >= 0) ensurePluginCfgObj("computer-use")["approval_timeout_ms"] = ms;
          }
        }
      }
      continue;
    }

    if (current_top_id == "plugin-market") {
      if (market_indexes_indent >= 0 &&
          (indent > market_indexes_indent || (indent == market_indexes_indent && t.starts_with("- ")))) {
        if (t.starts_with("- ")) {
          const std::string url = unquote(std::string_view(t).substr(2));
          if (!url.empty()) {
            auto& mcfg = ensurePluginCfgObj("plugin-market");
            if (!mcfg.contains("indexes") || !mcfg["indexes"].is_array()) {
              mcfg["indexes"] = nlohmann::json::array();
            }
            mcfg["indexes"].push_back(url);
          }
          continue;
        }
        market_indexes_indent = -1;
      }
      market_indexes_indent = -1;
      if (indent != section_field_indent) continue;
      std::string k, v;
      if (splitKeyValue(t, k, v)) {
        if (k == "indexes") {
          ensurePluginCfgObj("plugin-market")["indexes"] = nlohmann::json::array();
          if (v != "[]") market_indexes_indent = indent;
        }
      }
      continue;
    }

    // 解析 llm-deepseek：仅读取 baseURL / models / retryPolicy，屏蔽不支持嵌套块
    if (current_top_id == "llm-deepseek") {
      if (ds_config_indent < 0) {
        if (indent <= 2 && t.starts_with("config:")) {
          const std::string tail = trim(std::string_view(t).substr(7));
          if (tail.empty() || tail.front() == '#') ds_config_indent = indent;
        }
        continue;
      }
      if (indent <= ds_config_indent) {
        flushDsModel();
        ds_retry_state.reset();
        ds_config_indent = -1;
        ds_field_indent = -1;
        continue;
      }
      if (ds_retry_state.consumeLine(indent, t, cfg.deepseek_retry_policy)) continue;
      if (ds_models_indent >= 0) {
        if (ds_model_item_indent < 0 && indent >= ds_models_indent && t.starts_with("- ")) {
          ds_model_item_indent = indent;
        }
        if (ds_model_item_indent >= 0 &&
            (indent > ds_model_item_indent || (indent == ds_model_item_indent && t.starts_with("- ")))) {
          if (indent == ds_model_item_indent && t.starts_with("- ")) {
            flushDsModel();
            has_ds_model = true;
            std::string k, v;
            if (splitKeyValue(trim(std::string_view(t).substr(2)), k, v) && k == "id") {
              ds_cur_model.id = v;
            }
            continue;
          }
          if (has_ds_model) {
            if (ds_input_indent >= 0) {
              if (indent >= ds_input_indent && t.starts_with("- ")) {
                std::string mod = unquote(std::string_view(t).substr(2));
                if (!mod.empty()) ds_cur_model.input_modalities.push_back(std::move(mod));
                continue;
              }
              ds_input_indent = -1;
            }
            if (indent == ds_model_item_indent + 2) {
              std::string k, v;
              if (splitKeyValue(t, k, v)) {
                if (k == "id") ds_cur_model.id = v;
                else if (k == "name") ds_cur_model.name = v;
                else if (k == "contextWindow") ds_cur_model.context_window = parseInt64Or(v, 0);
                else if (k == "maxTokens") ds_cur_model.max_tokens = static_cast<int>(parseInt64Or(v, 0));
                else if (k == "inputModalities" || k == "input") ds_input_indent = indent;
              }
            }
          }
          continue;
        }
      }
      flushDsModel();
      ds_models_indent = -1;
      ds_model_item_indent = -1;

      if (ds_field_indent < 0) ds_field_indent = indent;
      if (indent != ds_field_indent) continue;

      std::string k, v;
      if (splitKeyValue(t, k, v)) {
        if (k == "baseURL") {
          cfg.deepseek_base_url = v;
        } else if (k == "models") {
          cfg.deepseek_models.clear();
          cfg.deepseek_models_overridden = true;
          if (v != "[]") {
            ds_models_indent = indent;
            ds_model_item_indent = -1;
          }
        } else if (k == "retryPolicy") {
          cfg.deepseek_retry_policy = RetryPolicyConfig{};
          ds_retry_state.root_indent = indent;
        }
      }
      continue;
    }

    // 解析 llm-pi-ai：仅读取 providers 下的受支持字段，屏蔽 headers/modelOverrides/thinkingBudgets 等不支持嵌套块
    if (current_top_id == "llm-pi-ai") {
      if (!in_pi_providers) {
        if (t.starts_with("providers:")) {
          const std::string tail = trim(std::string_view(t).substr(10));
          if (tail.empty() || tail.front() == '#') {
            in_pi_providers = true;
            providers_indent = indent;
          }
        }
        continue;
      }

      if (indent <= providers_indent) {
        flushProvider();
        in_pi_providers = false;
        continue;
      }

      if (provider_key_indent < 0) {
        provider_key_indent = indent;
      }

      if (indent == provider_key_indent && !t.starts_with("- ")) {
        flushProvider();
        std::string k, v;
        if (splitKeyValue(t, k, v)) {
          cur_provider.provider_id = k;
          cur_provider.display_name = k;
          has_cur_provider = true;
        }
        continue;
      }

      if (!has_cur_provider) continue;

      if (pi_retry_state.consumeLine(indent, t, cur_provider.retry_policy)) continue;

      if (provider_compat_indent >= 0) {
        if (indent > provider_compat_indent) {
          if (indent == provider_compat_indent + 2) {
            std::string ck, cv;
            if (splitKeyValue(t, ck, cv)) {
              if (ck == "promptCacheKeyMode" && (cv == "auto" || cv == "enabled" || cv == "disabled")) {
                cur_provider.compat.prompt_cache_key_mode = cv;
              } else if (ck == "requiresNonNullAssistantContent" && (cv == "true" || cv == "false")) {
                cur_provider.compat.requires_non_null_assistant_content = (cv == "true");
              } else if (ck == "requiresToolsWithToolHistory" && (cv == "true" || cv == "false")) {
                cur_provider.compat.requires_tools_with_tool_history = (cv == "true");
              } else if (ck == "thinkingFormat" && !cv.empty()) {
                cur_provider.thinking_format = cv;
              }
            }
          }
          continue;
        }
        provider_compat_indent = -1;
      }

      if (models_list_indent >= 0) {
        if (model_item_indent < 0 && indent >= models_list_indent && t.starts_with("- ")) {
          model_item_indent = indent;
        }
        if (model_item_indent >= 0 &&
            (indent > model_item_indent || (indent == model_item_indent && t.starts_with("- ")))) {
          if (indent == model_item_indent && t.starts_with("- ")) {
            flushModel();
            has_cur_model = true;
            std::string k, v;
            if (splitKeyValue(trim(std::string_view(t).substr(2)), k, v) && k == "id") {
              cur_model.id = v;
            }
            continue;
          }
          if (has_cur_model) {
            if (input_indent >= 0) {
              if (indent >= input_indent && t.starts_with("- ")) {
                std::string mod = unquote(std::string_view(t).substr(2));
                if (!mod.empty()) cur_model.input_modalities.push_back(std::move(mod));
                continue;
              }
              input_indent = -1;
            }
            if (reasoning_indent >= 0) {
              if (indent > reasoning_indent) {
                std::string k, v;
                if (splitKeyValue(t, k, v)) {
                  const std::string wire = (v == "null" || v == "~") ? "" : v;
                  cur_model.reasoning_efforts.emplace_back(k, wire);
                  continue;
                }
              }
              reasoning_indent = -1;
            }
            if (indent == model_item_indent + 2) {
              std::string k, v;
              if (splitKeyValue(t, k, v)) {
                if (k == "id") cur_model.id = v;
                else if (k == "name") cur_model.name = v;
                else if (k == "contextWindow") cur_model.context_window = parseInt64Or(v, 0);
                else if (k == "maxTokens") cur_model.max_tokens = static_cast<int>(parseInt64Or(v, 0));
                else if (k == "reasoningEfforts") {
                  cur_model.reasoning_efforts_specified = true;
                  if (v == "false") {
                    cur_model.has_reasoning_efforts = false;
                    cur_model.reasoning_efforts.clear();
                  } else {
                    cur_model.has_reasoning_efforts = true;
                    if (v != "{}") reasoning_indent = indent;
                  }
                  input_indent = -1;
                } else if (k == "input" || k == "inputModalities") {
                  input_indent = indent;
                  reasoning_indent = -1;
                }
              }
            }
          }
          continue;
        }
      }

      flushModel();
      models_list_indent = -1;
      model_item_indent = -1;

      if (provider_field_indent < 0) provider_field_indent = indent;
      if (indent != provider_field_indent) continue;  // 屏蔽 headers/modelOverrides/thinkingBudgets 等不支持嵌套子块

      std::string k, v;
      if (splitKeyValue(t, k, v)) {
        if (k == "displayName" && !v.empty()) cur_provider.display_name = v;
        else if (k == "apiKeyEnv") cur_provider.api_key_env = v;
        else if (k == "api") cur_provider.protocol = v;
        else if (k == "baseURL") cur_provider.base_url = v;
        else if (k == "requestImageMaxDimension") {
          const int64_t val = parseInt64Or(v, 0);
          if (val > 0 && val <= std::numeric_limits<int>::max()) {
            cur_provider.request_image_max_dimension = static_cast<int>(val);
          }
        } else if (k == "models") {
          cur_provider.models_overridden = true;
          if (v != "[]") {
            models_list_indent = indent;
            model_item_indent = -1;
          }
        } else if (k == "retryPolicy") {
          cur_provider.retry_policy = RetryPolicyConfig{};
          pi_retry_state.root_indent = indent;
        } else if (k == "compat") {
          provider_compat_indent = indent;
        }
      }
      continue;
    }

    // 其余未在白名单中的外部插件段落静默跳过
  }

  // 统一在解析结束后裁决 blockSystemInput：ui-cua 权威优先，cua-windows 仅在 ui-cua 未显式设置时兼容生效
  if (ui_cua_block_input.has_value()) {
    ensurePluginCfgObj("computer-use")["block_system_input"] = *ui_cua_block_input;
  } else if (cua_win_block_input.has_value()) {
    ensurePluginCfgObj("computer-use")["block_system_input"] = *cua_win_block_input;
  }

  flushAllowedModelItem();
  flushDefaultModelItem();
  flushDsModel();
  flushProvider();
}

}  // namespace dsh::compat
