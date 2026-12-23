#include "compat/cordis_patch_sync_internal.h"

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

namespace dsh::compat::cordis_patch_detail {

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

}  // namespace dsh::compat::cordis_patch_detail
