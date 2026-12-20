#include "compat/cordis_patch_sync.h"

#include "base/utf.h"
#include "compat/cordis_yaml_utils.h"
#include "compat/locks.h"
#include "compat/paths.h"

#include <algorithm>

#include <chrono>
#include <cmath>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::compat {

namespace {

#ifdef _WIN32
constexpr std::string_view kShellSectionId = "pwsh-sandbox";
constexpr std::string_view kShellPackageName = "@deepseek-ai/dsh-pwsh-sandbox";
#else
constexpr std::string_view kShellSectionId = "bash-sandbox";
constexpr std::string_view kShellPackageName = "@deepseek-ai/dsh-bash-sandbox";
#endif

constexpr const char* kCordisPatchHeader[] = {
    "# Your patch layer for this dsh profile, applied after every bundle layer:",
    "# a top-level YAML array of loader patch entries (id-targeted config",
    "# overrides, disables, and insert lists; `!!js` expressions allowed).",
};

// ---- 结构化等价比较（用于脏段判定与逐项增量保留） ----

bool sameRetryPolicy(const RetryPolicyConfig& a, const RetryPolicyConfig& b) {
  if (a.mode != b.mode || a.max_retries != b.max_retries || a.retryable_codes != b.retryable_codes ||
      a.initial_delay_ms != b.initial_delay_ms || a.max_delay_ms != b.max_delay_ms ||
      a.jitter_ratio.has_value() != b.jitter_ratio.has_value()) {
    return false;
  }
  if (a.jitter_ratio.has_value() && std::fabs(*a.jitter_ratio - *b.jitter_ratio) > 1e-9) {
    return false;
  }
  return true;
}

bool sameCompat(const OpenAiCompatConfig& a, const OpenAiCompatConfig& b) {
  return a.prompt_cache_key_mode == b.prompt_cache_key_mode &&
         a.requires_non_null_assistant_content == b.requires_non_null_assistant_content &&
         a.requires_tools_with_tool_history == b.requires_tools_with_tool_history;
}

bool sameModelDef(const ModelDefinition& a, const ModelDefinition& b) {
  return a.id == b.id && a.name == b.name && a.context_window == b.context_window &&
         a.max_tokens == b.max_tokens && a.input_modalities == b.input_modalities &&
         a.reasoning_efforts_specified == b.reasoning_efforts_specified &&
         a.has_reasoning_efforts == b.has_reasoning_efforts &&
         a.reasoning_efforts == b.reasoning_efforts;
}

bool sameThinkingBudgets(const ThinkingBudgets& a, const ThinkingBudgets& b) {
  return a.minimal == b.minimal && a.low == b.low && a.medium == b.medium && a.high == b.high;
}

bool sameModelOverride(const ModelOverride& a, const ModelOverride& b) {
  return a.name == b.name && a.context_window == b.context_window && a.max_tokens == b.max_tokens &&
         a.input_modalities == b.input_modalities && a.disable_reasoning == b.disable_reasoning &&
         a.reasoning_efforts_specified == b.reasoning_efforts_specified &&
         a.reasoning_efforts == b.reasoning_efforts;
}

bool sameModelOverrides(const std::vector<std::pair<std::string, ModelOverride>>& a,
                        const std::vector<std::pair<std::string, ModelOverride>>& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i].first != b[i].first || !sameModelOverride(a[i].second, b[i].second)) return false;
  }
  return true;
}

bool sameProvider(const ModelRouteProfile& a, const ModelRouteProfile& b) {
  if (a.provider_id != b.provider_id || a.display_name != b.display_name ||
      a.protocol != b.protocol || a.api_explicit != b.api_explicit || a.base_url != b.base_url ||
      a.api_key_env != b.api_key_env || a.thinking_format != b.thinking_format ||
      a.request_image_max_dimension != b.request_image_max_dimension ||
      a.models_overridden != b.models_overridden ||
      a.headers != b.headers || !sameThinkingBudgets(a.thinking_budgets, b.thinking_budgets) ||
      a.cache_retention != b.cache_retention || a.transport != b.transport ||
      a.timeout_ms != b.timeout_ms || !sameModelOverrides(a.model_overrides, b.model_overrides) ||
      !sameRetryPolicy(a.retry_policy, b.retry_policy) ||
      !sameCompat(a.compat, b.compat) ||
      a.models.size() != b.models.size()) {
    return false;
  }
  for (size_t i = 0; i < a.models.size(); ++i) {
    if (!sameModelDef(a.models[i], b.models[i])) return false;
  }
  return true;
}

bool sameProviderList(const std::vector<ModelRouteProfile>& a, const std::vector<ModelRouteProfile>& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (!sameProvider(a[i], b[i])) return false;
  }
  return true;
}

const PluginSavedState* findPluginState(const NativeUiConfig& cfg, std::string_view pid) {
  auto it = cfg.plugins.find(std::string(pid));
  return it == cfg.plugins.end() ? nullptr : &it->second;
}

// 常驻基础共享插件（默认启用）：将缺省 nullopt 与显式 true 视为等价，避免启动期 exportSavedStates 触发虚假脏写
bool sameBasePluginSavedState(const NativeUiConfig& a, const NativeUiConfig& b, std::string_view pid) {
  const auto* pa = findPluginState(a, pid);
  const auto* pb = findPluginState(b, pid);
  const bool ea = (pa && pa->enabled.has_value()) ? *pa->enabled : true;
  const bool eb = (pb && pb->enabled.has_value()) ? *pb->enabled : true;
  const nlohmann::json ca = (pa && pa->config.is_object()) ? pa->config : nlohmann::json::object();
  const nlohmann::json cb = (pb && pb->config.is_object()) ? pb->config : nlohmann::json::object();
  return ea == eb && ca == cb;
}

// 实验性共享配置插件（启停开关归 dsh-native/config.json，仅比对共享 config 字段）
bool samePluginConfigOnly(const NativeUiConfig& a, const NativeUiConfig& b, std::string_view pid) {
  const auto* pa = findPluginState(a, pid);
  const auto* pb = findPluginState(b, pid);
  const nlohmann::json ca = (pa && pa->config.is_object()) ? pa->config : nlohmann::json::object();
  const nlohmann::json cb = (pb && pb->config.is_object()) ? pb->config : nlohmann::json::object();
  return ca == cb;
}

std::string jsonStrOr(const nlohmann::json& obj, const char* key) {
  if (!obj.is_object() || !obj.contains(key) || !obj[key].is_string()) return {};
  return obj[key].get<std::string>();
}

// CUA 嵌套配置块回写：按 JSON 对象结构生成 YAML 标量树（仅需对象/标量，不含列表）
void appendJsonYamlChildren(const nlohmann::json& obj, int indent, std::vector<std::string>& out) {
  for (const auto& item : obj.items()) {
    const std::string pad = yaml::indentStr(indent);
    const std::string key = yaml::formatKey(item.key());
    if (item.value().is_object()) {
      if (item.value().empty()) {
        out.push_back(pad + key + ": {}");
      } else {
        out.push_back(pad + key + ":");
        appendJsonYamlChildren(item.value(), indent + 2, out);
      }
      continue;
    }
    if (item.value().is_boolean()) {
      out.push_back(pad + key + ": " + (item.value().get<bool>() ? "true" : "false"));
    } else if (item.value().is_number_integer() || item.value().is_number_unsigned()) {
      out.push_back(pad + key + ": " + std::to_string(item.value().get<int64_t>()));
    } else if (item.value().is_number_float()) {
      out.push_back(pad + key + ": " + yaml::formatDoubleClean(item.value().get<double>()));
    } else if (item.value().is_string()) {
      out.push_back(pad + key + ": " + yaml::formatScalar(item.value().get<std::string>()));
    } else if (item.value().is_null()) {
      out.push_back(pad + key + ": null");
    }
  }
}

// 生成 section.config 下缩进 4 的命名对象块；空对象表示删除该块
void appendJsonYamlBlock(std::string_view key, const nlohmann::json& value, std::vector<std::string>& out) {
  if (!value.is_object() || value.empty()) return;
  out.push_back("    " + yaml::formatKey(key) + ":");
  appendJsonYamlChildren(value, 6, out);
}

// ---- YAML 片段渲染（遵循 llm-pi-ai / llm-deepseek / mcp-client 配置 Schema） ----

void appendRetryPolicyYaml(std::vector<std::string>& out, int base_indent, const RetryPolicyConfig& rp) {
  if (rp.isInherited()) return;
  out.push_back(yaml::indentStr(base_indent) + "retryPolicy:");
  out.push_back(yaml::indentStr(base_indent + 2) + "mode: " + yaml::formatScalar(rp.mode));
  if (rp.max_retries.has_value()) {
    out.push_back(yaml::indentStr(base_indent + 2) + "maxRetries: " + std::to_string(*rp.max_retries));
  }
  if (!rp.retryable_codes.empty()) {
    out.push_back(yaml::indentStr(base_indent + 2) + "retryableCodes:");
    for (const auto& code : rp.retryable_codes) {
      out.push_back(yaml::indentStr(base_indent + 4) + "- " + yaml::formatScalar(code));
    }
  }
  if (rp.initial_delay_ms.has_value() || rp.max_delay_ms.has_value() || rp.jitter_ratio.has_value()) {
    out.push_back(yaml::indentStr(base_indent + 2) + "backoff:");
    if (rp.initial_delay_ms.has_value()) {
      out.push_back(yaml::indentStr(base_indent + 4) + "initialDelayMs: " + std::to_string(*rp.initial_delay_ms));
    }
    if (rp.max_delay_ms.has_value()) {
      out.push_back(yaml::indentStr(base_indent + 4) + "maxDelayMs: " + std::to_string(*rp.max_delay_ms));
    }
    if (rp.jitter_ratio.has_value()) {
      out.push_back(yaml::indentStr(base_indent + 4) + "jitterRatio: " + yaml::formatDoubleClean(*rp.jitter_ratio));
    }
  }
}

void appendModelsYaml(std::vector<std::string>& out,
                      int base_indent,
                      const std::vector<ModelDefinition>& models,
                      bool is_deepseek) {
  if (models.empty()) {
    out.push_back(yaml::indentStr(base_indent) + "models: []");
    return;
  }
  out.push_back(yaml::indentStr(base_indent) + "models:");
  for (const auto& m : models) {
    if (m.id.empty()) continue;
    out.push_back(yaml::indentStr(base_indent + 2) + "- id: " + yaml::formatScalar(m.id));
    if (!m.name.empty() && (!is_deepseek || m.name != m.id)) {
      out.push_back(yaml::indentStr(base_indent + 4) + "name: " + yaml::formatScalar(m.name));
    }
    if (m.context_window > 0) {
      out.push_back(yaml::indentStr(base_indent + 4) + "contextWindow: " + std::to_string(m.context_window));
    }
    if (m.max_tokens > 0) {
      out.push_back(yaml::indentStr(base_indent + 4) + "maxTokens: " + std::to_string(m.max_tokens));
    }
    if (!m.input_modalities.empty()) {
      out.push_back(yaml::indentStr(base_indent + 4) + (is_deepseek ? "inputModalities:" : "input:"));
      for (const auto& mod : m.input_modalities) {
        out.push_back(yaml::indentStr(base_indent + 6) + "- " + yaml::formatScalar(mod));
      }
    }
    if (!is_deepseek) {
      if (m.has_reasoning_efforts) {
        if (m.reasoning_efforts.empty()) {
          out.push_back(yaml::indentStr(base_indent + 4) + "reasoningEfforts: {}");
        } else {
          out.push_back(yaml::indentStr(base_indent + 4) + "reasoningEfforts:");
          for (const auto& [lvl, wire] : m.reasoning_efforts) {
            out.push_back(yaml::indentStr(base_indent + 6) + yaml::formatKey(lvl) + ": " +
                          (wire.empty() ? "null" : yaml::formatScalar(wire)));
          }
        }
      } else if (m.reasoning_efforts_specified) {
        out.push_back(yaml::indentStr(base_indent + 4) + "reasoningEfforts: false");
      }
    }
  }
}

// 任意字符串值始终加双引号：headers / override 名称等是字符串类型，纯数字、版本号、1e3 等
// 不加引号会被 YAML 解析成数字或布尔而丢失原拼写（rc.4 schema 也要求 string）
std::string formatQuotedYamlString(std::string_view val) {
  std::string out;
  out.reserve(val.size() + 2);
  out.push_back('"');
  for (const char c : val) {
    if (c == '\\' || c == '"') {
      out.push_back('\\');
      out.push_back(c);
    } else if (c == '\n') {
      out.append("\\n");
    } else if (c == '\r') {
      out.append("\\r");
    } else if (c == '\t') {
      out.append("\\t");
    } else {
      out.push_back(c);
    }
  }
  out.push_back('"');
  return out;
}

// rc.4 headers: Record<string,string>，按键的原始顺序逐行输出
void appendHeadersYaml(std::vector<std::string>& out,
                       int base_indent,
                       const std::vector<std::pair<std::string, std::string>>& headers) {
  if (headers.empty()) return;
  out.push_back(yaml::indentStr(base_indent) + "headers:");
  for (const auto& [name, value] : headers) {
    out.push_back(yaml::indentStr(base_indent + 2) + yaml::formatKey(name) + ": " + formatQuotedYamlString(value));
  }
}

// rc.4 modelOverrides: Record<modelId, Omit<ModelProfile, "id">>，保留顺序与显式声明的字段
void appendModelOverridesYaml(std::vector<std::string>& out,
                              int base_indent,
                              const std::vector<std::pair<std::string, ModelOverride>>& overrides) {
  if (overrides.empty()) return;
  out.push_back(yaml::indentStr(base_indent) + "modelOverrides:");
  const int mi = base_indent + 2;
  for (const auto& [model_id, ov] : overrides) {
    const bool has_fields = !ov.name.empty() || ov.context_window > 0 || ov.max_tokens > 0 ||
                            !ov.input_modalities.empty() || ov.disable_reasoning ||
                            ov.reasoning_efforts_specified || !ov.reasoning_efforts.empty();
    if (!has_fields) {
      // 空覆盖必须写成流式空映射，否则读回会变成 null
      out.push_back(yaml::indentStr(mi) + yaml::formatKey(model_id) + ": {}");
      continue;
    }
    out.push_back(yaml::indentStr(mi) + yaml::formatKey(model_id) + ":");
    const int oi = mi + 2;
    if (!ov.name.empty()) {
      out.push_back(yaml::indentStr(oi) + "name: " + formatQuotedYamlString(ov.name));
    }
    if (ov.context_window > 0) {
      out.push_back(yaml::indentStr(oi) + "contextWindow: " + std::to_string(ov.context_window));
    }
    if (ov.max_tokens > 0) {
      out.push_back(yaml::indentStr(oi) + "maxTokens: " + std::to_string(ov.max_tokens));
    }
    if (!ov.input_modalities.empty()) {
      out.push_back(yaml::indentStr(oi) + "input:");
      for (const auto& mod : ov.input_modalities) {
        out.push_back(yaml::indentStr(oi + 2) + "- " + formatQuotedYamlString(mod));
      }
    }
    if (ov.disable_reasoning) {
      out.push_back(yaml::indentStr(oi) + "reasoningEfforts: false");
    } else if (ov.reasoning_efforts_specified || !ov.reasoning_efforts.empty()) {
      if (ov.reasoning_efforts.empty()) {
        out.push_back(yaml::indentStr(oi) + "reasoningEfforts: {}");
      } else {
        out.push_back(yaml::indentStr(oi) + "reasoningEfforts:");
        for (const auto& [lvl, wire] : ov.reasoning_efforts) {
          out.push_back(yaml::indentStr(oi + 2) + yaml::formatKey(lvl) + ": " +
                        (wire.empty() ? "null" : formatQuotedYamlString(wire)));
        }
      }
    }
  }
}

void appendSingleProviderYaml(std::vector<std::string>& out,
                              int key_indent,
                              const ModelRouteProfile& p) {
  if (p.provider_id.empty()) return;
  out.push_back(yaml::indentStr(key_indent) + yaml::formatKey(p.provider_id) + ":");
  const int fi = key_indent + 2;
  if (!p.display_name.empty() && p.display_name != p.provider_id) {
    out.push_back(yaml::indentStr(fi) + "displayName: " + yaml::formatScalar(p.display_name));
  }
  if (!p.api_key_env.empty()) {
    out.push_back(yaml::indentStr(fi) + "apiKeyEnv: " + yaml::formatScalar(p.api_key_env));
  }
  // 协议覆盖仅在显式声明时写回；目录路由严格依据 api_explicit。
  // 非目录的自定义路由保留旧程序化入口兼容：直接设置了非默认 protocol 而尚未带标记时仍写出 api。
  const bool emit_api = !p.protocol.empty() &&
                        (p.api_explicit || (!p.is_catalog && p.protocol != "openai-completions"));
  if (emit_api) {
    out.push_back(yaml::indentStr(fi) + "api: " + yaml::formatScalar(p.protocol));
  }
  if (!p.base_url.empty()) {
    out.push_back(yaml::indentStr(fi) + "baseURL: " + yaml::formatScalar(p.base_url));
  }
  if (p.request_image_max_dimension > 0) {
    out.push_back(yaml::indentStr(fi) + "requestImageMaxDimension: " +
                  std::to_string(p.request_image_max_dimension));
  }
  appendHeadersYaml(out, fi, p.headers);
  if (!p.thinking_budgets.empty()) {
    out.push_back(yaml::indentStr(fi) + "thinkingBudgets:");
    if (p.thinking_budgets.minimal.has_value()) {
      out.push_back(yaml::indentStr(fi + 2) + "minimal: " + std::to_string(*p.thinking_budgets.minimal));
    }
    if (p.thinking_budgets.low.has_value()) {
      out.push_back(yaml::indentStr(fi + 2) + "low: " + std::to_string(*p.thinking_budgets.low));
    }
    if (p.thinking_budgets.medium.has_value()) {
      out.push_back(yaml::indentStr(fi + 2) + "medium: " + std::to_string(*p.thinking_budgets.medium));
    }
    if (p.thinking_budgets.high.has_value()) {
      out.push_back(yaml::indentStr(fi + 2) + "high: " + std::to_string(*p.thinking_budgets.high));
    }
  }
  if (!p.cache_retention.empty()) {
    out.push_back(yaml::indentStr(fi) + "cacheRetention: " + yaml::formatScalar(p.cache_retention));
  }
  if (!p.transport.empty()) {
    out.push_back(yaml::indentStr(fi) + "transport: " + yaml::formatScalar(p.transport));
  }
  if (p.timeout_ms.has_value()) {
    out.push_back(yaml::indentStr(fi) + "timeoutMs: " + std::to_string(*p.timeout_ms));
  }
  auto isSupportedThinkingFormat = [](std::string_view tf) noexcept {
    return tf == "openai" || tf == "deepseek" || tf == "openrouter" || tf == "together" ||
           tf == "baseten" || tf == "zai" || tf == "qwen" || tf == "chat-template" ||
           tf == "qwen-chat-template" || tf == "string-thinking" || tf == "ant-ling";
  };
  const bool valid_tf = isSupportedThinkingFormat(p.thinking_format);
  if (!p.compat.isDefault() || valid_tf) {
    out.push_back(yaml::indentStr(fi) + "compat:");
    if (valid_tf) {
      out.push_back(yaml::indentStr(fi + 2) + "thinkingFormat: " + yaml::formatScalar(p.thinking_format));
    }
    if (!p.compat.prompt_cache_key_mode.empty()) {
      out.push_back(yaml::indentStr(fi + 2) + "promptCacheKeyMode: " +
                    yaml::formatScalar(p.compat.prompt_cache_key_mode));
    }
    if (p.compat.requires_non_null_assistant_content.has_value()) {
      out.push_back(yaml::indentStr(fi + 2) + "requiresNonNullAssistantContent: " +
                    (*p.compat.requires_non_null_assistant_content ? "true" : "false"));
    }
    if (p.compat.requires_tools_with_tool_history.has_value()) {
      out.push_back(yaml::indentStr(fi + 2) + "requiresToolsWithToolHistory: " +
                    (*p.compat.requires_tools_with_tool_history ? "true" : "false"));
    }
  }
  appendRetryPolicyYaml(out, fi, p.retry_policy);
  if (p.models_overridden || !p.models.empty()) {
    appendModelsYaml(out, fi, p.models, false);
  }
  appendModelOverridesYaml(out, fi, p.model_overrides);
}

// 从现有 llm-pi-ai.config.providers 中提取各 provider 的原始 YAML 片段（归一化到 6 空格缩进），供未变动项原样保留
std::unordered_map<std::string, std::vector<std::string>> extractExistingProviderBlocks(
    const std::vector<std::string>& lines) {
  std::unordered_map<std::string, std::vector<std::string>> out;
  size_t s_begin = 0;
  size_t s_end = 0;
  if (!yaml::findSectionRange(lines, "llm-pi-ai", s_begin, s_end)) return out;

  int cfg_indent = -1;
  size_t prov_line = s_end;
  int prov_indent = -1;
  for (size_t i = s_begin + 1; i < s_end; ++i) {
    const std::string t = yaml::trim(lines[i]);
    if (t.empty() || t.front() == '#') continue;
    const int ind = yaml::leadingSpaces(lines[i]);
    std::string k, v;
    if (!yaml::splitKeyValue(t, k, v)) continue;
    if (cfg_indent < 0) {
      if (ind <= 2 && k == "config" && v.empty()) cfg_indent = ind;
      continue;
    }
    if (ind <= cfg_indent) break;
    if (k == "providers" && v.empty()) {
      prov_line = i;
      prov_indent = ind;
      break;
    }
  }
  if (prov_line == s_end) return out;

  int key_indent = -1;
  std::string cur_key;
  size_t cur_start = s_end;
  auto flush = [&](size_t end_pos) {
    if (cur_key.empty() || cur_start >= end_pos) return;
    while (end_pos > cur_start + 1 && yaml::trim(lines[end_pos - 1]).empty()) --end_pos;
    std::vector<std::string> raw_slice(lines.begin() + static_cast<std::ptrdiff_t>(cur_start),
                                       lines.begin() + static_cast<std::ptrdiff_t>(end_pos));
    std::vector<std::string> blk;
    blk.reserve(raw_slice.size());
    yaml::reindentAppend(blk, raw_slice, 6 - key_indent);
    out[cur_key] = std::move(blk);
    cur_key.clear();
  };

  for (size_t i = prov_line + 1; i < s_end; ++i) {
    const std::string t = yaml::trim(lines[i]);
    if (t.empty() || t.front() == '#') continue;
    const int ind = yaml::leadingSpaces(lines[i]);
    if (ind <= prov_indent) {
      flush(i);
      return out;
    }
    if (key_indent < 0) key_indent = ind;
    if (ind == key_indent && !t.starts_with("- ")) {
      flush(i);
      std::string k, v;
      if (yaml::splitKeyValue(t, k, v) && !k.empty()) {
        cur_key = std::move(k);
        cur_start = i;
      }
    }
  }
  flush(s_end);
  return out;
}

std::vector<std::string> renderProvidersSubBlockIncremental(
    const std::vector<std::string>& existing_lines,
    const std::vector<ModelRouteProfile>& providers,
    const std::vector<ModelRouteProfile>& baseline_providers) {
  std::vector<std::string> out;
  if (providers.empty()) return out;

  const auto disk_blocks = extractExistingProviderBlocks(existing_lines);
  std::unordered_map<std::string, const ModelRouteProfile*> base_map;
  for (const auto& bp : baseline_providers) {
    base_map[bp.provider_id] = &bp;
  }

  out.push_back("    providers:");
  for (const auto& p : providers) {
    if (p.provider_id.empty()) continue;
    auto bit = base_map.find(p.provider_id);
    auto dit = disk_blocks.find(p.provider_id);
    // 若该提供商相对基线未改动且磁盘存在原块，则按字节原样保留（保全 headers/timeoutMs/modelOverrides 等扩展字段）
    if (bit != base_map.end() && dit != disk_blocks.end() && sameProvider(p, *bit->second)) {
      for (const auto& ln : dit->second) out.push_back(ln);
    } else {
      appendSingleProviderYaml(out, 6, p);
    }
  }
  return out;
}

}  // namespace

int64_t readFileMtimeMs(const std::filesystem::path& path) {
  std::error_code ec;
  const auto ft = std::filesystem::last_write_time(toNativeLongPath(path), ec);
  if (ec) return 0;
  return std::chrono::duration_cast<std::chrono::milliseconds>(ft.time_since_epoch()).count();
}

bool isSharedCordisBasePluginId(std::string_view plugin_id) noexcept {
  return plugin_id == "subagent" || plugin_id == "web-search";
}

bool isSharedCordisConfigPluginId(std::string_view plugin_id) noexcept {
  return plugin_id == "cot-translation" || plugin_id == "plugin-market" ||
         plugin_id == "agent-loop" || plugin_id == "shell" || plugin_id == "timeline";
}

Result<bool> syncSharedSettingsToCordisPatch(const std::filesystem::path& desktop_patch_path,
                                             const NativeUiConfig& cfg,
                                             const NativeUiConfig& baseline) {
  // 1. 逐段判定共享配置脏标志：若全部未变则跳过磁盘写入，避免无意义覆写配置文件
  const bool dirty_ui_settings = (cfg.show_code_work_view != baseline.show_code_work_view);
  const bool dirty_ui_chat =
      (cfg.step_display_mode != baseline.step_display_mode ||
       cfg.step_collapse_timing != baseline.step_collapse_timing ||
       cfg.folded_replies != baseline.folded_replies ||
       cfg.show_usage_stats != baseline.show_usage_stats ||
       cfg.link_opening != baseline.link_opening);
  const bool dirty_ui_theme =
      (cfg.theme_preference != baseline.theme_preference ||
       cfg.font_size != baseline.font_size ||
       cfg.code_font_size != baseline.code_font_size ||
       cfg.terminal_font_size != baseline.terminal_font_size ||
       cfg.text_font_family != baseline.text_font_family ||
       cfg.code_font_family != baseline.code_font_family ||
       cfg.terminal_font_family != baseline.terminal_font_family);
  const bool dirty_ui_conv = (cfg.busy_enter_behavior != baseline.busy_enter_behavior);
  const bool dirty_locale = (cfg.language != baseline.language);
  const bool dirty_action_cards = (cfg.action_cards_enabled != baseline.action_cards_enabled);
  const bool dirty_session_log = (cfg.session_log_upload_enabled != baseline.session_log_upload_enabled);
  const bool dirty_default_model =
      (cfg.default_provider != baseline.default_provider ||
       cfg.default_model != baseline.default_model ||
       cfg.default_reasoning_effort != baseline.default_reasoning_effort);
  const bool dirty_preset = (cfg.default_agent_preset != baseline.default_agent_preset);
  const bool dirty_permission = (cfg.default_permission_mode != baseline.default_permission_mode);
  const bool dirty_deepseek =
      (cfg.deepseek_base_url != baseline.deepseek_base_url ||
       cfg.deepseek_models_overridden != baseline.deepseek_models_overridden ||
       cfg.deepseek_models.size() != baseline.deepseek_models.size() ||
       !sameRetryPolicy(cfg.deepseek_retry_policy, baseline.deepseek_retry_policy) ||
       [&]() {
         for (size_t i = 0; i < cfg.deepseek_models.size(); ++i) {
           if (!sameModelDef(cfg.deepseek_models[i], baseline.deepseek_models[i])) return true;
         }
         return false;
       }());
  const bool dirty_providers = !sameProviderList(cfg.custom_providers, baseline.custom_providers);
  const bool dirty_subagent = !sameBasePluginSavedState(cfg, baseline, "subagent");
  const bool dirty_web = !sameBasePluginSavedState(cfg, baseline, "web-search");
  const bool dirty_cot = !samePluginConfigOnly(cfg, baseline, "cot-translation");
  const bool dirty_market = !samePluginConfigOnly(cfg, baseline, "plugin-market");
  const bool dirty_agent_loop = !samePluginConfigOnly(cfg, baseline, "agent-loop");
  const bool dirty_shell = !samePluginConfigOnly(cfg, baseline, "shell");
  const bool dirty_timeline = !samePluginConfigOnly(cfg, baseline, "timeline");
  // Windows 默认启用 ui-cua，其余平台默认关闭；恢复平台默认值时清理对应键，反向设置时必须持久写入
  auto cuaEnabled = [](const NativeUiConfig& c) {
    const auto* st = findPluginState(c, "computer-use");
    return (st && st->enabled.has_value()) ? *st->enabled : kDefaultCuaEnabled;
  };
  auto cuaSharedBool = [](const NativeUiConfig& c, const char* key, bool fallback) {
    const auto* st = findPluginState(c, "computer-use");
    if (!st || !st->config.is_object() || !st->config.contains(key) || !st->config[key].is_boolean()) return fallback;
    return st->config[key].get<bool>();
  };
  auto cuaSharedInt64 = [](const NativeUiConfig& c, const char* key, int64_t fallback) {
    const auto* st = findPluginState(c, "computer-use");
    if (!st || !st->config.is_object() || !st->config.contains(key) || !st->config[key].is_number_integer()) {
      return fallback;
    }
    return st->config[key].get<int64_t>();
  };
  const bool cua_enabled = cuaEnabled(cfg);
  auto cuaCfgJson = [](const NativeUiConfig& c, const char* wire_key, const char* legacy_key,
                       const nlohmann::json& fallback) -> nlohmann::json {
    const auto* st = findPluginState(c, "computer-use");
    if (!st || !st->config.is_object()) return fallback;
    if (st->config.contains(wire_key) && !st->config[wire_key].is_null()) return st->config[wire_key];
    if (legacy_key && st->config.contains(legacy_key) && !st->config[legacy_key].is_null()) return st->config[legacy_key];
    return fallback;
  };
  const bool cua_block_input = cuaSharedBool(cfg, "block_system_input", true);
  const bool cua_block_preview = cuaSharedBool(cfg, "block_preview", false);
  const bool cua_block_animations = cuaSharedBool(cfg, "block_animations", false);
  const bool cua_offer_skill = cuaSharedBool(cfg, "offer_skill", true);
  const int64_t cua_approval_timeout_ms =
      std::clamp<int64_t>(cuaSharedInt64(cfg, "approval_timeout_ms", 30'000), 0, 2'147'483'647);
  // 新 cua-windows 共享字段：UI 内部旧 snake 键与上游 camelCase 键归一后参与 dirty 判定
  const nlohmann::json cua_require_sys = cuaCfgJson(cfg, "requireSystemInputApproval", nullptr, true);
  const nlohmann::json cua_agent_preset = cuaCfgJson(cfg, "agentPreset", nullptr, "ptc");
  const nlohmann::json cua_recent_activity = cuaCfgJson(cfg, "recentActivityWindowMs", nullptr, 30'000);
  const nlohmann::json cua_max_app_matches = cuaCfgJson(cfg, "maxAppMatches", "max_app_matches", 20);
  const nlohmann::json cua_timeout = cuaCfgJson(cfg, "timeoutMs", "timeout_ms", 60'000);
  const nlohmann::json cua_max_elements = cuaCfgJson(cfg, "max_elements", "maxElements", 2000);
  const nlohmann::json cua_max_depth = cuaCfgJson(cfg, "max_depth", "maxDepth", 25);
  const nlohmann::json cua_max_hold = cuaCfgJson(cfg, "maxClickHoldMs", "max_click_hold_ms", 5000);
  const nlohmann::json cua_drag_duration = cuaCfgJson(cfg, "dragDurationMs", "drag_duration_ms", 400);
  const nlohmann::json cua_drag_steps = cuaCfgJson(cfg, "dragSteps", "drag_steps", 20);
  const nlohmann::json cua_max_clipboard_bytes = cuaCfgJson(cfg, "maxClipboardBytes", nullptr, 33'554'432);
  const nlohmann::json cua_input_gap = cuaCfgJson(cfg, "inputGap", nullptr, nlohmann::json());
  const nlohmann::json cua_standalone_run_code = cuaCfgJson(cfg, "standaloneRunCode", nullptr, nlohmann::json());
  const nlohmann::json cua_screenshot_target = cuaCfgJson(cfg, "screenshotTarget", nullptr, nlohmann::json());
  auto cuaValChanged = [&](const char* wire_key, const char* legacy_key, const nlohmann::json& fallback) {
    return cuaCfgJson(cfg, wire_key, legacy_key, fallback) != cuaCfgJson(baseline, wire_key, legacy_key, fallback);
  };
  const bool dirty_ui_cua =
      (cua_enabled != cuaEnabled(baseline) ||
       cua_block_input != cuaSharedBool(baseline, "block_system_input", true) ||
       cua_block_preview != cuaSharedBool(baseline, "block_preview", false) ||
       cua_block_animations != cuaSharedBool(baseline, "block_animations", false));
  const bool dirty_cua_windows =
      (cua_offer_skill != cuaSharedBool(baseline, "offer_skill", true) ||
       cua_approval_timeout_ms !=
           std::clamp<int64_t>(cuaSharedInt64(baseline, "approval_timeout_ms", 30'000), 0, 2'147'483'647) ||
       cuaValChanged("requireSystemInputApproval", nullptr, true) ||
       cuaValChanged("agentPreset", nullptr, "ptc") ||
       cuaValChanged("recentActivityWindowMs", nullptr, 30'000) ||
       cuaValChanged("maxAppMatches", "max_app_matches", 20) ||
       cuaValChanged("timeoutMs", "timeout_ms", 60'000) ||
       cuaValChanged("max_elements", "maxElements", 2000) ||
       cuaValChanged("max_depth", "maxDepth", 25) ||
       cuaValChanged("maxClickHoldMs", "max_click_hold_ms", 5000) ||
       cuaValChanged("dragDurationMs", "drag_duration_ms", 400) ||
       cuaValChanged("dragSteps", "drag_steps", 20) ||
       cuaValChanged("maxClipboardBytes", nullptr, 33'554'432) ||
       cuaValChanged("inputGap", nullptr, nlohmann::json()) ||
       cuaValChanged("standaloneRunCode", nullptr, nlohmann::json()) ||
       cuaValChanged("screenshotTarget", nullptr, nlohmann::json()));

  const bool any_dirty =
      dirty_ui_settings || dirty_ui_chat || dirty_ui_theme || dirty_ui_conv || dirty_locale ||
      dirty_action_cards || dirty_session_log || dirty_default_model || dirty_preset ||
      dirty_permission || dirty_deepseek || dirty_providers ||
      dirty_subagent || dirty_web || dirty_cot || dirty_market ||
      dirty_agent_loop || dirty_shell || dirty_timeline || dirty_ui_cua || dirty_cua_windows;
  if (!any_dirty) {
    return false;
  }

  auto lock = FileLock::acquire(desktop_patch_path, 5'000);
  if (!lock) return lock.error();

  std::string raw;
  bool file_existed = false;
  {
    std::ifstream in(toNativeLongPath(desktop_patch_path), std::ios::binary);
    if (in.is_open()) {
      file_existed = true;
      std::ostringstream ss;
      ss << in.rdbuf();
      raw = ss.str();
      // 剥离前导 UTF-8 BOM，避免首行 "- id:" 匹配失败导致重复追加或误写空数组
      utf::stripUtf8BomInPlace(raw);
    }
  }
  const bool uses_crlf = (raw.find("\r\n") != std::string::npos);

  std::vector<std::string> lines;
  if (file_existed && !raw.empty()) {
    std::istringstream iss(raw);
    std::string ln;
    while (std::getline(iss, ln)) {
      if (!ln.empty() && ln.back() == '\r') ln.pop_back();
      lines.push_back(std::move(ln));
    }
  } else {
    for (const char* hdr : kCordisPatchHeader) lines.emplace_back(hdr);
  }

  bool any_changed = false;

  // 2. 10 项共享标量设置（仅 patch 脏段）
  const std::string collapse_wire = (cfg.step_collapse_timing == "next_input") ? "next-input" : "completion";
  const std::string folded_wire = (cfg.folded_replies == "final_only") ? "final" : "all";
  const std::string usage_wire = cfg.show_usage_stats ? "detailed" : "compact";
  std::string locale_wire = cfg.language;
  if (locale_wire == "zh-CN") locale_wire = "zh";
  else if (locale_wire == "en-US") locale_wire = "en";

  if (dirty_ui_settings) {
    any_changed |= yaml::patchSectionInPlace(lines, {"ui-settings", "@deepseek-ai/dsh-client-ui-settings", {
        {"enabled", cfg.show_code_work_view ? "true" : "false", cfg.show_code_work_view, true},
    }});
  }
  if (dirty_ui_chat) {
    any_changed |= yaml::patchSectionInPlace(lines, {"ui-chat", "@deepseek-ai/dsh-client-ui-chat", {
        {"transcriptView", cfg.step_display_mode, cfg.step_display_mode == "standard", false},
        {"collapseTiming", collapse_wire, collapse_wire == "completion", false},
        {"foldedReplies", folded_wire, folded_wire == "all", false},
        {"performanceUsage", usage_wire, usage_wire == "detailed", false},
        {"linkOpening", cfg.link_opening, cfg.link_opening == "sidebar", false},
    }});
  }
  if (dirty_ui_theme) {
    int parsed_font_size = 14;
    try { parsed_font_size = std::clamp(std::stoi(cfg.font_size), 10, 22); } catch (...) {}
    const std::string fs_str = std::to_string(parsed_font_size);
    const std::string cfs_str = std::to_string(std::clamp(cfg.code_font_size, 10, 16));
    const std::string tfs_str = std::to_string(std::clamp(cfg.terminal_font_size, 10, 20));
    any_changed |= yaml::patchSectionInPlace(lines, {"ui-theme", "@deepseek-ai/dsh-client-ui-theme", {
        {"preference", cfg.theme_preference, cfg.theme_preference == "system", false, false},
        {"fontSize", fs_str, parsed_font_size == 14, true, false},
        {"codeFontSize", cfs_str, cfg.code_font_size == 11, true, false},
        {"terminalFontSize", tfs_str, cfg.terminal_font_size == 13, true, false},
        {"textFontFamily", cfg.text_font_family, cfg.text_font_family.empty(), false, true},
        {"codeFontFamily", cfg.code_font_family, cfg.code_font_family.empty(), false, true},
        {"terminalFontFamily", cfg.terminal_font_family, cfg.terminal_font_family.empty(), false, true},
    }});
  }
  if (dirty_ui_conv) {
    any_changed |= yaml::patchSectionInPlace(lines, {"ui-conversation", "@deepseek-ai/dsh-client-ui-conversation", {
        {"busyEnter", cfg.busy_enter_behavior, cfg.busy_enter_behavior == "queue", false, false},
    }});
  }
  if (dirty_locale) {
    any_changed |= yaml::patchSectionInPlace(lines, {"locale", "@deepseek-ai/dsh-client-locale", {
        {"preference", locale_wire, locale_wire.empty(), false, true},
    }});
  }
  if (dirty_action_cards) {
    any_changed |= yaml::patchSectionInPlace(lines, {"action-cards", "@deepseek-ai/dsh-action-cards", {
        {"enabled", cfg.action_cards_enabled ? "true" : "false", cfg.action_cards_enabled, true, false},
    }});
  }
  if (dirty_session_log) {
    any_changed |= yaml::patchSectionInPlace(lines, {"session-log-deepseek", "@deepseek-ai/dsh-session-log-deepseek", {
        // 两层配置共享同一份 Yaml，显式关闭也要覆盖上层的开启设置。
        {"enabled", cfg.session_log_upload_enabled ? "true" : "false", false, true, false},
    }});
  }
  if (dirty_default_model) {
    // agent-default-model 的 provider/model 为必填项；reasoningEffort 恢复为 off 时移除该键以使用默认值
    any_changed |= yaml::patchSectionInPlace(lines, {"agent-default-model", "@deepseek-ai/dsh-agent-default-model", {
        {"provider", cfg.default_provider, false, false, false},
        {"model", cfg.default_model, false, false, false},
        {"reasoningEffort", cfg.default_reasoning_effort, cfg.default_reasoning_effort == "off", false, true},
    }});
  }
  if (dirty_preset) {
    // 设置页仅改写易失字段 selectedDefault，避免修改 default 触发配置重载
    any_changed |= yaml::patchSectionInPlace(lines, {"agent-preset-registry", "@deepseek-ai/dsh-agent-preset-registry", {
        {"selectedDefault", cfg.default_agent_preset, cfg.default_agent_preset == "standard", false, false},
    }});
  }
  if (dirty_permission && cfg.default_permission_mode != "auto") {
    // Cordis 配置按段整块替换 config，当段不存在或现有 config: 尚未包含 presets: 时补齐内置 3 档 presets
    size_t perm_s = 0;
    size_t perm_e = 0;
    const bool has_perm_sec = yaml::findSectionRange(lines, "permission", perm_s, perm_e);
    size_t perm_cfg_begin = perm_e;
    size_t perm_cfg_end = perm_e;
    bool has_perm_presets = false;
    if (has_perm_sec) {
      int cfg_ind = -1;
      for (size_t i = perm_s + 1; i < perm_e; ++i) {
        const std::string t = yaml::trim(lines[i]);
        if (t.empty() || t.front() == '#') continue;
        const int ind = yaml::leadingSpaces(lines[i]);
        if (cfg_ind < 0) {
          if (ind <= 2 && t.starts_with("config:")) {
            perm_cfg_begin = i;
            perm_cfg_end = i + 1;
            cfg_ind = ind;
          }
        } else {
          if (ind <= cfg_ind) break;
          perm_cfg_end = i + 1;
          std::string pk, pv;
          if (yaml::splitKeyValue(t, pk, pv) && pk == "presets") has_perm_presets = true;
        }
      }
    }
    if (!has_perm_sec || !has_perm_presets) {
      if (cfg.default_permission_mode != "workspace-write") {
        std::vector<std::string> perm_cfg = {
            "  config:",
            "    presets:",
            "      read-only:",
            "        sandbox: read-only",
            "        approval: ask",
            "      workspace-write:",
            "        sandbox: workspace-write",
            "        approval: ask",
            "      danger-full-access:",
            "        sandbox: danger-full-access",
            "        approval: never",
            "    defaultPreset: " + yaml::formatScalar(cfg.default_permission_mode),
        };
        if (!has_perm_sec) {
          yaml::stripTopLevelEmptySequence(lines);
          lines.push_back("- id: permission");
          lines.push_back("  name: \"@deepseek-ai/dsh-permission-presets\"");
          for (auto& pl : perm_cfg) lines.push_back(std::move(pl));
        } else if (perm_cfg_begin < perm_e) {
          lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(perm_cfg_begin),
                      lines.begin() + static_cast<std::ptrdiff_t>(perm_cfg_end));
          lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(perm_cfg_begin), perm_cfg.begin(), perm_cfg.end());
        } else {
          lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(perm_e), perm_cfg.begin(), perm_cfg.end());
        }
        any_changed = true;
      } else if (has_perm_sec && perm_cfg_begin < perm_e) {
        // 切回默认 workspace-write 且现有段缺少 presets: 时移除陈旧 config:，恢复 bundle/base 默认配置
        lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(perm_cfg_begin),
                    lines.begin() + static_cast<std::ptrdiff_t>(perm_cfg_end));
        any_changed = true;
      }
    } else {
      any_changed |= yaml::patchSectionInPlace(lines, {"permission", "@deepseek-ai/dsh-permission-presets", {
          {"defaultPreset", cfg.default_permission_mode, cfg.default_permission_mode == "workspace-write", false, false},
      }});
    }
  }

  // 3. DeepSeek 官方配置（llm-deepseek，包名 @deepseek-ai/dsh-llm-deepseek-api-key）
  if (dirty_deepseek) {
    constexpr std::string_view kDeepSeekPkg = "@deepseek-ai/dsh-llm-deepseek-api-key";
    std::vector<std::string> base_url_blk;
    if (!cfg.deepseek_base_url.empty()) {
      base_url_blk.push_back("    baseURL: " + yaml::formatScalar(cfg.deepseek_base_url));
    }
    any_changed |= yaml::patchConfigSubBlock(lines, "llm-deepseek", kDeepSeekPkg, "baseURL", base_url_blk);

    std::vector<std::string> ds_models_blk;
    if (cfg.deepseek_models_overridden) {
      appendModelsYaml(ds_models_blk, 4, cfg.deepseek_models, true);
    }
    any_changed |= yaml::patchConfigSubBlock(lines, "llm-deepseek", kDeepSeekPkg, "models", ds_models_blk);

    std::vector<std::string> ds_retry_blk;
    appendRetryPolicyYaml(ds_retry_blk, 4, cfg.deepseek_retry_policy);
    any_changed |= yaml::patchConfigSubBlock(lines, "llm-deepseek", kDeepSeekPkg, "retryPolicy", ds_retry_blk);
  }

  // 4. 第三方与自定义模型提供商（llm-pi-ai，按 provider_id 增量更新，未变动项原样保留扩展高级字段）
  if (dirty_providers) {
    auto prov_blk = renderProvidersSubBlockIncremental(lines, cfg.custom_providers, baseline.custom_providers);
    any_changed |= yaml::patchConfigSubBlock(lines, "llm-pi-ai", "@deepseek-ai/dsh-llm-pi-ai", "providers", prov_blk);
  }

  // 5. 共享插件配置（subagent / web-search / agent-loop / shell / timeline / cot-translation / plugin-market）
  if (dirty_subagent) {
    const auto* st = findPluginState(cfg, "subagent");
    const nlohmann::json pc = (st && st->config.is_object()) ? st->config : nlohmann::json::object();
    const bool disabled = st && st->enabled.has_value() && !(*st->enabled);
    any_changed |= yaml::patchSectionDisabled(lines, "subagent", "@deepseek-ai/dsh-subagent", disabled);

    // 恢复默认（键被擦除或等于默认值）时显式删除原 YAML 键并在段空时清理空段
    const bool has_max_active = pc.contains("max_active") && pc["max_active"].is_number_integer();
    const int max_active = has_max_active ? pc["max_active"].get<int>() : 8;
    const bool has_max_depth = pc.contains("max_depth") && pc["max_depth"].is_number_integer();
    const int max_depth = has_max_depth ? pc["max_depth"].get<int>() : 1;
    any_changed |= yaml::patchSectionInPlace(lines, {"subagent", "@deepseek-ai/dsh-subagent", {
        {"maxActiveSubagents", std::to_string(max_active), !has_max_active || max_active == 8, true, true},
        {"maxDepth", std::to_string(max_depth), !has_max_depth || max_depth == 1, true, true},
    }});

    const bool has_allow_sel = pc.contains("allow_model_selection") && pc["allow_model_selection"].is_boolean();
    const bool allow_sel = has_allow_sel ? pc["allow_model_selection"].get<bool>() : false;
    any_changed |= yaml::patchSectionInPlace(lines, {
        "subagent-model-selection-settings",
        "@deepseek-ai/dsh-tool-subagent/model-selection-settings",
        {{"enabled", allow_sel ? "true" : "false", !has_allow_sel || !allow_sel, true, true}},
    });

    {
      std::vector<std::string> am_blk;
      if (pc.contains("allowed_models") && pc["allowed_models"].is_array() && !pc["allowed_models"].empty()) {
        for (const auto& item : pc["allowed_models"]) {
          if (!item.is_string()) continue;
          const std::string s = item.get<std::string>();
          const size_t slash = s.find('/');
          if (slash == std::string::npos || slash == 0 || slash + 1 >= s.size()) continue;
          if (am_blk.empty()) am_blk.push_back("    allowedModels:");
          am_blk.push_back("      - provider: " + yaml::formatScalar(s.substr(0, slash)));
          am_blk.push_back("        model: " + yaml::formatScalar(s.substr(slash + 1)));
        }
      }
      any_changed |= yaml::patchConfigSubBlock(lines, "subagent-model-selection-settings",
                                               "@deepseek-ai/dsh-tool-subagent/model-selection-settings",
                                               "allowedModels", am_blk);
    }
    {
      std::vector<std::string> dm_blk;
      const std::string dm = jsonStrOr(pc, "default_model");
      const size_t slash = dm.find('/');
      if (slash != std::string::npos && slash > 0 && slash + 1 < dm.size()) {
        dm_blk.push_back("    defaultModel:");
        dm_blk.push_back("      provider: " + yaml::formatScalar(dm.substr(0, slash)));
        dm_blk.push_back("      model: " + yaml::formatScalar(dm.substr(slash + 1)));
      }
      any_changed |= yaml::patchConfigSubBlock(lines, "subagent-model-selection-settings",
                                               "@deepseek-ai/dsh-tool-subagent/model-selection-settings",
                                               "defaultModel", dm_blk);
    }
  }

  if (dirty_web) {
    const auto* st = findPluginState(cfg, "web-search");
    const nlohmann::json pc = (st && st->config.is_object()) ? st->config : nlohmann::json::object();
    const bool disabled = st && st->enabled.has_value() && !(*st->enabled);
    any_changed |= yaml::patchSectionDisabled(lines, "web", "@deepseek-ai/dsh-web", disabled);

    // web 段：auto/空时省略并删除 searchProvider；写入 searchProvider 且未显式指定 fetchProvider 时显式写 http 避免歧义
    const std::string sp_raw = jsonStrOr(pc, "search_provider");
    const std::string sp = (sp_raw.empty() || sp_raw == "auto") ? std::string{} : sp_raw;
    const std::string fp_raw = jsonStrOr(pc, "fetch_provider");
    const bool fp_is_default = sp.empty() && (fp_raw.empty() || fp_raw == "http");
    const std::string eff_fp = fp_raw.empty() ? (sp.empty() ? std::string{} : std::string{"http"}) : fp_raw;
    any_changed |= yaml::patchSectionInPlace(lines, {"web", "@deepseek-ai/dsh-web", {
        {"searchProvider", sp, sp.empty(), false, true},
        {"fetchProvider", eff_fp, fp_is_default, false, true},
    }});

    // web-deepseek-api 段：与 web-search-deepseek 严格隔离（searchBaseURL 绑定 search_base_url）
    auto normBilling = [](std::string v) {
      if (v == "api_key") return std::string{"api-key"};
      return (v == "account" || v == "api-key") ? v : std::string{};
    };
    const bool has_cnt = pc.contains("result_count") && pc["result_count"].is_number_integer();
    const int cnt = has_cnt ? pc["result_count"].get<int>() : 10;
    const std::string sb = normBilling(jsonStrOr(pc, "search_billing"));
    const std::string fb = normBilling(jsonStrOr(pc, "fetch_billing"));
    const std::string search_key_ref = jsonStrOr(pc, "search_api_key_ref");
    const std::string search_base_url = jsonStrOr(pc, "search_base_url");
    const std::string fetch_key_ref = jsonStrOr(pc, "fetch_api_key_ref");
    const std::string fetch_base_url = jsonStrOr(pc, "fetch_base_url");
    any_changed |= yaml::patchSectionInPlace(lines, {"web-deepseek-api", "@deepseek-ai/dsh-web-deepseek-api", {
        {"count", std::to_string(cnt), !has_cnt || cnt == 10 || cnt < 1, true, true},
        {"searchBilling", sb, sb.empty(), false, true},
        {"fetchBilling", fb, fb.empty(), false, true},
        {"searchApiKeyEnv", search_key_ref, search_key_ref.empty(), false, true},
        {"searchBaseURL", search_base_url, search_base_url.empty(), false, true},
        {"fetchApiKeyEnv", fetch_key_ref, fetch_key_ref.empty(), false, true},
        {"fetchBaseURL", fetch_base_url, fetch_base_url.empty(), false, true},
    }});

    // web-search-deepseek 段：仅同步 Messages 服务端搜索专属字段
    const std::string official_base = jsonStrOr(pc, "base_url");
    const bool has_mu = pc.contains("max_uses") && pc["max_uses"].is_number_integer();
    const int mu = has_mu ? pc["max_uses"].get<int>() : 5;
    const std::string official_key_ref = jsonStrOr(pc, "api_key_ref");
    any_changed |= yaml::patchSectionInPlace(lines, {"web-search-deepseek", "@deepseek-ai/dsh-web-search-deepseek", {
        {"baseURL", official_base, official_base.empty(), false, true},
        {"maxUses", std::to_string(mu), !has_mu || mu == 5 || mu < 1, true, true},
        {"apiKeyEnv", official_key_ref, official_key_ref.empty() || official_key_ref == "DEEPSEEK_API_KEY", false, true},
    }});
  }

  if (dirty_agent_loop) {
    const auto* st = findPluginState(cfg, "agent-loop");
    const nlohmann::json pc = (st && st->config.is_object()) ? st->config : nlohmann::json::object();
    const bool has_mp = pc.contains("max_parallel") && pc["max_parallel"].is_number_integer();
    const int64_t mp = has_mp ? pc["max_parallel"].get<int64_t>() : 10;
    any_changed |= yaml::patchSectionInPlace(lines, {"agent-loop", "@deepseek-ai/dsh-agent-loop", {
        {"maxParallelToolCalls", std::to_string(mp), !has_mp || mp == 10 || mp < 1, true, true},
    }});
  }

  if (dirty_shell) {
    const auto* st = findPluginState(cfg, "shell");
    const nlohmann::json pc = (st && st->config.is_object()) ? st->config : nlohmann::json::object();
    const bool has_to = pc.contains("timeout_ms") && pc["timeout_ms"].is_number_integer();
    const int64_t to_ms = has_to ? pc["timeout_ms"].get<int64_t>() : 120'000;
    const bool has_mo = pc.contains("max_output_bytes") && pc["max_output_bytes"].is_number_integer();
    const int64_t max_out = has_mo ? pc["max_output_bytes"].get<int64_t>() : 64'000;
    any_changed |= yaml::patchSectionInPlace(lines, {std::string(kShellSectionId), std::string(kShellPackageName), {
        {"timeoutMs", std::to_string(to_ms), !has_to || to_ms == 120'000 || to_ms <= 0, true, true},
        {"maxOutputBytes", std::to_string(max_out), !has_mo || max_out == 64'000 || max_out <= 0, true, true},
    }});
  }

  if (dirty_timeline) {
    const auto* st = findPluginState(cfg, "timeline");
    const nlohmann::json pc = (st && st->config.is_object()) ? st->config : nlohmann::json::object();
    const std::string lang = jsonStrOr(pc, "language");
    const bool has_dec = pc.contains("progress_decimals") && pc["progress_decimals"].is_number_integer();
    const int dec = has_dec ? std::clamp(pc["progress_decimals"].get<int>(), 0, 3) : 2;
    const bool has_seg = pc.contains("segmented_progress") && pc["segmented_progress"].is_boolean();
    const bool seg = has_seg ? pc["segmented_progress"].get<bool>() : true;
    const bool has_rt = pc.contains("replace_todo") && pc["replace_todo"].is_boolean();
    const bool allow_todo = has_rt ? !pc["replace_todo"].get<bool>() : false;
    const bool has_ao = pc.contains("auto_open_sidebar") && pc["auto_open_sidebar"].is_boolean();
    const bool auto_open = has_ao ? pc["auto_open_sidebar"].get<bool>() : true;
    const bool has_rem = pc.contains("reminder_iterations") && pc["reminder_iterations"].is_number_integer();
    const int64_t rem = has_rem ? pc["reminder_iterations"].get<int64_t>() : 24;
    const bool has_rep = pc.contains("reports_enabled") && pc["reports_enabled"].is_boolean();
    const bool reports = has_rep ? pc["reports_enabled"].get<bool>() : true;

    any_changed |= yaml::patchSectionInPlace(lines, {"timeline-experimental", "@deepseek-ai/dsh-timeline", {
        {"language", lang, lang.empty() || lang == "ui", false, true},
        {"progressDecimals", std::to_string(dec), !has_dec || dec == 2, true, true},
        {"segmentedProgress", seg ? "true" : "false", !has_seg || seg, true, true},
        {"allowTodo", allow_todo ? "true" : "false", !has_rt || !allow_todo, true, true},
        {"autoOpenSidebar", auto_open ? "true" : "false", !has_ao || auto_open, true, true},
        {"reminderIterations", std::to_string(rem), !has_rem || rem == 24 || rem < 1, true, true},
        {"reportsEnabled", reports ? "true" : "false", !has_rep || reports, true, true},
    }});
  }

  if (dirty_cot) {
    const auto* st = findPluginState(cfg, "cot-translation");
    const nlohmann::json pc = (st && st->config.is_object()) ? st->config : nlohmann::json::object();
    const std::string prov = jsonStrOr(pc, "provider");
    std::string lang = jsonStrOr(pc, "target_language");
    if (lang == "zh-CN") lang = "zh";
    any_changed |= yaml::patchSectionInPlace(lines, {
        "cot-translation",
        "@deepseek-ai/dsh-experimental-client-ui-cot-translation",
        {
            {"provider", prov, prov.empty() || prov == "bing", false, true},
            {"targetLanguage", lang, lang.empty() || lang == "auto", false, true},
        },
    });
  }

  if (dirty_market) {
    const auto* st = findPluginState(cfg, "plugin-market");
    const nlohmann::json pc = (st && st->config.is_object()) ? st->config : nlohmann::json::object();

    if (pc.contains("indexes") && pc["indexes"].is_array()) {
      std::vector<std::string> idx_blk;
      if (!pc["indexes"].empty()) {
        idx_blk.push_back("    indexes:");
        for (const auto& u : pc["indexes"]) {
          if (u.is_string() && !u.get_ref<const std::string&>().empty()) {
            idx_blk.push_back("      - " + yaml::formatScalar(u.get<std::string>()));
          }
        }
      }
      any_changed |= yaml::patchConfigSubBlock(lines, "plugin-market", "@deepseek-ai/dsh-plugin-market",
                                               "indexes", idx_blk);
    }
  }

  // blockSystemInput 以 ui-cua 为唯一写入权威：确保 ui-cua 承载当前有效值，并移除 cua-windows 的遗留副本，
  // 否则 ui-cua 恢复默认值（键被清理）后，旧版 cua-windows 键仍会在加载时兜底生效，导致热更新失效
  auto syncBlockInputAuthority = [&]() -> bool {
    bool changed = yaml::patchSectionInPlace(lines, {"ui-cua", "@deepseek-ai/dsh-cua", {
        {"blockSystemInput", cua_block_input ? "true" : "false", cua_block_input, true, true},
    }});
    changed |= yaml::patchSectionInPlace(lines, {"cua-windows", "@deepseek-ai/dsh-cua-windows", {
        {"blockSystemInput", "", true, true, true},
    }});
    return changed;
  };

  if (dirty_ui_cua) {
    // ui-cua（@deepseek-ai/dsh-cua）仅承载 4 项桌面界面偏好键，恢复平台默认值时清理对应键及空段
    any_changed |= yaml::patchSectionInPlace(lines, {"ui-cua", "@deepseek-ai/dsh-cua", {
        {"enabled", cua_enabled ? "true" : "false", cua_enabled == kDefaultCuaEnabled, true, true},
        {"blockSystemInput", cua_block_input ? "true" : "false", cua_block_input, true, true},
        {"blockPreview", cua_block_preview ? "true" : "false", !cua_block_preview, true, true},
        {"blockAnimations", cua_block_animations ? "true" : "false", !cua_block_animations, true, true},
    }});
    any_changed |= syncBlockInputAuthority();
  }

  if (dirty_cua_windows) {
    // cua-windows（@deepseek-ai/dsh-cua-windows）承载除 blockSystemInput 外的 CUA 共享字段；同步清理 ui-cua 中已归口的旧副本
    const std::string timeout_wire =
        (cua_approval_timeout_ms == 0) ? "false" : std::to_string(cua_approval_timeout_ms);
    std::vector<yaml::SyncKv> entries;
    entries.push_back({"offerSkill", cua_offer_skill ? "true" : "false", cua_offer_skill, true, true});
    entries.push_back({"approvalTimeoutMs", timeout_wire, cua_approval_timeout_ms == 30'000, true, true});
    auto pushJsonScalar = [&](const char* key, const nlohmann::json& value, const nlohmann::json& def) {
      yaml::SyncKv kv;
      kv.key = key;
      kv.is_default = (value == def);
      kv.remove_when_default = true;
      if (value.is_boolean()) {
        kv.value = value.get<bool>() ? "true" : "false";
        kv.raw_literal = true;
      } else if (value.is_number_integer()) {
        kv.value = std::to_string(value.get<int64_t>());
        kv.raw_literal = true;
      } else if (value.is_string()) {
        kv.value = value.get<std::string>();
        kv.raw_literal = false;
      } else {
        return;
      }
      entries.push_back(std::move(kv));
    };
    pushJsonScalar("requireSystemInputApproval", cua_require_sys, true);
    pushJsonScalar("agentPreset", cua_agent_preset, "ptc");
    pushJsonScalar("recentActivityWindowMs", cua_recent_activity, 30'000);
    pushJsonScalar("maxAppMatches", cua_max_app_matches, 20);
    pushJsonScalar("timeoutMs", cua_timeout, 60'000);
    pushJsonScalar("maxElements", cua_max_elements, 2000);
    pushJsonScalar("maxDepth", cua_max_depth, 25);
    pushJsonScalar("maxClickHoldMs", cua_max_hold, 5000);
    pushJsonScalar("dragDurationMs", cua_drag_duration, 400);
    pushJsonScalar("dragSteps", cua_drag_steps, 20);
    pushJsonScalar("maxClipboardBytes", cua_max_clipboard_bytes, 33'554'432);
    any_changed |= yaml::patchSectionInPlace(lines, {"cua-windows", "@deepseek-ai/dsh-cua-windows", std::move(entries)});

    // blockSystemInput 已归口 ui-cua：移除 cua-windows 遗留键，并在 ui-cua 承载当前有效值
    any_changed |= syncBlockInputAuthority();

    // 嵌套块与 screenshotTarget 由详情页直接编辑，缺失即删除覆盖块以回到上游默认
    std::vector<std::string> gap_blk;
    appendJsonYamlBlock("inputGap", cua_input_gap, gap_blk);
    any_changed |= yaml::patchConfigSubBlock(lines, "cua-windows", "@deepseek-ai/dsh-cua-windows", "inputGap", gap_blk);
    std::vector<std::string> standalone_blk;
    appendJsonYamlBlock("standaloneRunCode", cua_standalone_run_code, standalone_blk);
    any_changed |= yaml::patchConfigSubBlock(lines, "cua-windows", "@deepseek-ai/dsh-cua-windows", "standaloneRunCode",
                                             standalone_blk);
    std::vector<std::string> screenshot_blk;
    appendJsonYamlBlock("screenshotTarget", cua_screenshot_target, screenshot_blk);
    any_changed |= yaml::patchConfigSubBlock(lines, "cua-windows", "@deepseek-ai/dsh-cua-windows", "screenshotTarget",
                                             screenshot_blk);

    any_changed |= yaml::patchSectionInPlace(lines, {"ui-cua", "@deepseek-ai/dsh-cua", {
        {"offerSkill", "true", true, true, true},
        {"approvalTimeoutMs", "30000", true, true, true},
    }});
  }

  if (!any_changed) {
    return false;
  }

  // 若全部条目被清空，补回顶层 "[]" 保持合法 YAML 序列以满足 Profile patch 校验
  bool has_top_sequence_item = false;
  for (const auto& l : lines) {
    const std::string t = yaml::trim(l);
    if (yaml::leadingSpaces(l) == 0 && (t.starts_with("- ") || t == "-")) {
      has_top_sequence_item = true;
      break;
    }
  }
  if (!has_top_sequence_item) {
    bool has_empty_arr = false;
    for (const auto& l : lines) {
      if (yaml::leadingSpaces(l) == 0 && yaml::trim(l) == "[]") {
        has_empty_arr = true;
        break;
      }
    }
    if (!has_empty_arr) lines.push_back("[]");
  }

  const char* eol = uses_crlf ? "\r\n" : "\n";
  std::string out;
  out.reserve(raw.size() + 512);
  for (size_t i = 0; i < lines.size(); ++i) {
    out += lines[i];
    out += eol;
  }
  if (file_existed && out == raw) {
    return false;
  }
  if (auto wr = writeFileAtomic(desktop_patch_path, out, false); !wr) {
    return wr.error();
  }
  return true;
}

}  // namespace dsh::compat
