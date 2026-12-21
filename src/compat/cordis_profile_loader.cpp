#include "compat/cordis_profile_loader.h"

#include "compat/cordis_yaml_utils.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dsh::compat {

namespace {

using OJson = nlohmann::ordered_json;

#ifdef _WIN32
constexpr std::string_view kShellSectionId = "pwsh-sandbox";
constexpr std::string_view kOtherShellSectionId = "bash-sandbox";
#else
constexpr std::string_view kShellSectionId = "bash-sandbox";
constexpr std::string_view kOtherShellSectionId = "pwsh-sandbox";
#endif

bool isJsExpr(const OJson& v) noexcept {
  return v.is_object() && v.contains("__jsExpr") && v["__jsExpr"].is_string();
}

std::string scalarText(const OJson& v) {
  if (v.is_string()) return v.get<std::string>();
  if (v.is_boolean()) return v.get<bool>() ? "true" : "false";
  if (v.is_number_integer()) return std::to_string(v.get<int64_t>());
  if (v.is_number_unsigned()) return std::to_string(v.get<uint64_t>());
  if (v.is_number_float()) return v.dump();
  return {};
}

std::optional<int64_t> asInt(const OJson& v) {
  if (v.is_number_integer()) return v.get<int64_t>();
  if (v.is_number_unsigned()) {
    const uint64_t u = v.get<uint64_t>();
    if (u <= static_cast<uint64_t>((std::numeric_limits<int64_t>::max)())) return static_cast<int64_t>(u);
    return std::nullopt;
  }
  if (v.is_number_float()) {
    const double d = v.get<double>();
    if (d >= -9.2e18 && d <= 9.2e18 && static_cast<double>(static_cast<int64_t>(d)) == d) return static_cast<int64_t>(d);
    return std::nullopt;
  }
  if (!v.is_string()) return std::nullopt;
  const std::string s = v.get<std::string>();
  if (s.empty()) return std::nullopt;
  char* end = nullptr;
  const long long n = std::strtoll(s.c_str(), &end, 10);
  if (!end || *end != '\0') return std::nullopt;
  return static_cast<int64_t>(n);
}

std::optional<double> asDouble(const OJson& v) {
  if (v.is_number()) return v.get<double>();
  if (!v.is_string()) return std::nullopt;
  const std::string s = v.get<std::string>();
  if (s.empty()) return std::nullopt;
  char* end = nullptr;
  const double d = std::strtod(s.c_str(), &end);
  if (!end || *end != '\0') return std::nullopt;
  return d;
}

std::optional<bool> asBool(const OJson& v) {
  if (v.is_boolean()) return v.get<bool>();
  if (v.is_string()) {
    const std::string s = v.get<std::string>();
    if (s == "true") return true;
    if (s == "false") return false;
  }
  return std::nullopt;
}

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

// rc.4 固定行集合：仅这些 id 会被映射到 DSH-N 配置；其余按未知段诊断。
bool isMappedRowId(std::string_view id) {
  static constexpr std::string_view kIds[] = {
      "progress-updates", "agent-default-model", "permission", "sandbox-policy", "agent-preset-registry",
      "ui-settings", "ui-conversation", "locale", "ui-locale", "ui-chat", "ui-theme", "action-cards",
      "session-log-deepseek", "subagent", "subagent-model-selection-settings", "web", "web-deepseek-api",
      "web-search-deepseek", "agent-loop", "pwsh-sandbox", "bash-sandbox", "timeline-experimental",
      "cot-translation", "cua-windows", "ui-cua", "plugin-market", "llm-deepseek", "llm-pi-ai"};
  for (const auto k : kIds) if (k == id) return true;
  return false;
}

// 由其它子系统读取的行：官方连接器与 MCP 服务器（不进入普通设置映射，也不报未知段）。
bool isHandledElsewhereRowId(std::string_view id) {
  static constexpr std::string_view kIds[] = {"feishu", "wecom", "dingtalk", "tencent-meeting", "notion",
                                              "tencent-docs", "linear", "upstream-skills"};
  for (const auto k : kIds) if (k == id) return true;
  return id.starts_with("mcp-") || id.starts_with("mcp_");
}

// 会被 DSH-N 消费的行配置顶层键：用于在应用前检测被消费字段子树中的 !!js。
bool isConsumedConfigKey(const std::string& rid, std::string_view k) {
  if (rid == "agent-default-model") return k == "provider" || k == "model" || k == "reasoningEffort";
  if (rid == "permission" || rid == "sandbox-policy") return k == "defaultPreset" || k == "mode";
  if (rid == "agent-preset-registry") return k == "selectedDefault" || k == "default" || k == "defaultPreset";
  if (rid == "ui-settings" || rid == "action-cards" || rid == "session-log-deepseek") return k == "enabled";
  if (rid == "ui-conversation") return k == "busyEnter";
  if (rid == "locale" || rid == "ui-locale") return k == "preference";
  if (rid == "ui-chat")
    return k == "transcriptView" || k == "performanceUsage" || k == "collapseTiming" || k == "foldedReplies" ||
           k == "linkOpening";
  if (rid == "ui-theme")
    return k == "preference" || k == "fontSize" || k == "codeFontSize" || k == "terminalFontSize" ||
           k == "textFontFamily" || k == "codeFontFamily" || k == "terminalFontFamily";
  if (rid == "subagent") return k == "maxActiveSubagents" || k == "maxDepth";
  if (rid == "subagent-model-selection-settings")
    return k == "enabled" || k == "allowedModels" || k == "defaultModel";
  if (rid == "web") return k == "searchProvider" || k == "fetchProvider";
  if (rid == "web-deepseek-api")
    return k == "count" || k == "searchBilling" || k == "fetchBilling" || k == "searchApiKeyEnv" ||
           k == "searchBaseURL" || k == "fetchApiKeyEnv" || k == "fetchBaseURL";
  if (rid == "web-search-deepseek") return k == "baseURL" || k == "apiKeyEnv" || k == "maxUses";
  if (rid == "agent-loop") return k == "maxParallelToolCalls";
  if (rid == "pwsh-sandbox" || rid == "bash-sandbox") return k == "timeoutMs" || k == "maxOutputBytes";
  if (rid == "timeline-experimental")
    return k == "language" || k == "progressDecimals" || k == "segmentedProgress" || k == "allowTodo" ||
           k == "autoOpenSidebar" || k == "reminderIterations" || k == "reportsEnabled";
  if (rid == "cot-translation") return k == "provider" || k == "targetLanguage";
  if (rid == "cua-windows")
    return k == "offerSkill" || k == "approvalTimeoutMs" || k == "blockSystemInput" ||
           k == "requireSystemInputApproval" || k == "agentPreset" || k == "recentActivityWindowMs" ||
           k == "maxAppMatches" || k == "timeoutMs" || k == "maxElements" || k == "maxDepth" ||
           k == "maxClickHoldMs" || k == "dragDurationMs" || k == "dragSteps" || k == "maxClipboardBytes" ||
           k == "inputGap" || k == "standaloneRunCode" || k == "screenshotTarget";
  if (rid == "ui-cua")
    return k == "enabled" || k == "blockSystemInput" || k == "blockPreview" || k == "blockAnimations" ||
           k == "offerSkill" || k == "approvalTimeoutMs";
  if (rid == "plugin-market") return k == "indexes";
  if (rid == "llm-deepseek") return k == "baseURL" || k == "models" || k == "retryPolicy";
  if (rid == "llm-pi-ai") return k == "providers";
  return false;
}

void addDiagnostic(std::vector<ConfigDiagnostic>& out,
                   const ConfigSource& src,
                   std::string code,
                   std::string path,
                   std::string message,
                   std::string detail = {}) {
  // 同一层同一行对同一路径只记录一次（一个 patch 只报一次），避免重复片段放大诊断
  for (const auto& d : out) {
    if (d.code == code && d.path == path && d.layer == src.layer && d.line == src.line) return;
  }
  ConfigDiagnostic d;
  d.code = std::move(code);
  d.message = std::move(message);
  d.layer = src.layer;
  d.file = src.file;
  d.line = src.line;
  d.path = std::move(path);
  d.detail = std::move(detail);
  out.push_back(std::move(d));
}

void putSource(std::vector<ConfigSource>& out, ConfigSource src, std::string key) {
  src.key = key;
  for (auto& s : out) {
    if (s.key == key) {
      s = std::move(src);
      return;
    }
  }
  out.push_back(std::move(src));
}

PluginSavedState& ensurePlugin(NativeUiConfig& cfg, const std::string& pid) { return cfg.plugins[pid]; }

nlohmann::json& ensurePluginConfig(NativeUiConfig& cfg, const std::string& pid) {
  auto& st = cfg.plugins[pid];
  if (!st.config.is_object()) st.config = nlohmann::json::object();
  return st.config;
}

void collectJsLeaves(const OJson& v, const std::string& prefix, std::vector<std::pair<std::string, std::string>>& out) {
  if (isJsExpr(v)) {
    out.emplace_back(prefix, v["__jsExpr"].get<std::string>());
    return;
  }
  if (v.is_object()) {
    for (auto it = v.begin(); it != v.end(); ++it) {
      collectJsLeaves(it.value(), prefix.empty() ? it.key() : prefix + "." + it.key(), out);
    }
  } else if (v.is_array()) {
    for (size_t i = 0; i < v.size(); ++i) collectJsLeaves(v[i], prefix + "." + std::to_string(i), out);
  }
}

// ---- 层叠组合的中间结构 ----

struct ConfigFragment {
  std::string row_id;
  OJson config = OJson::object();
  ConfigSource src;
  bool from_insert = false;
  bool js_expression = false;  // config: !!js <expr>
  std::string js_source;
};

struct DisabledFinal {
  bool present = false;
  bool value = false;
  bool is_js = false;
  std::string js_source;
  ConfigSource src;
};

struct RowInfo {
  std::string id;
  bool has_name = false;
  std::string name;
  bool is_group = false;      // rc.4 group entry：后续行内 insert 可向其 config 追加子项
  std::string parent_id;      // 所属 group 行；根行与 group 自身为空（用于 disabled 向下传播）
  ConfigSource origin;
  DisabledFinal disabled;
};

struct RowComposition {
  std::unordered_map<std::string, RowInfo> rows;
  std::vector<std::string> row_order;
  std::vector<ConfigFragment> fragments;
  // ensureInsertIds / ensureIds 共享的已用 id 与确定性计数器（跨全部层唯一）
  std::unordered_set<std::string> used_ids;
  // 被 group config 整体替换卸载的旧子行 id；后续非 insert override 不可把它们当根行复活（rc.4 目标不存在即跳过）。
  std::unordered_set<std::string> removed_child_ids;
  uint64_t next_auto_id = 1;
};

}  // namespace

// 按 provider_id 更新或追加提供商路由配置：后出现的同 id 片段覆盖己方声明的字段，
// 未声明的字段（含 models 中同 id 模型的未声明字段）继承既有定义。
void upsertProviderProfile(std::vector<ModelRouteProfile>& list, ModelRouteProfile p);

namespace {

class ConfigMapper {
 public:
  ConfigMapper(NativeUiConfig& cfg, std::vector<ConfigSource>& sources, std::vector<ConfigDiagnostic>& diags)
      : cfg_(cfg), sources_(sources), diags_(diags) {}

  void run(const RowComposition& comp);
  void applyConfig(const ConfigFragment& frag);

 private:
  void applyFinalDisabled(const RowInfo& row);
  void taintPlugin(const std::string& rid);
  void platformSkipped(const std::string& rid, const ConfigSource& src);
  void unknownField(const ConfigSource& src, const std::string& path);
  void invalidValue(const ConfigSource& src, const std::string& path, const std::string& detail);
  void parseRetryPolicy(const OJson& v, RetryPolicyConfig& out, const ConfigSource& src, const std::string& base);
  void parseCompat(const OJson& v, ModelRouteProfile& p, const ConfigSource& src, const std::string& base);
  ModelDefinition parsePiModel(const OJson& m, const ConfigSource& src, const std::string& base);
  ModelDefinition parseDeepSeekModel(const OJson& m, const ConfigSource& src, const std::string& base);
  void applyPiProvider(const OJson& pv, const std::string& pid, const ConfigSource& src);
  void applyCuaWindows(const OJson& obj, const ConfigSource& src);
  void applyUiCua(const OJson& obj, const ConfigSource& src);
  void applyDeepSeek(const OJson& obj, const ConfigSource& src);
  void applyModelSelection(const OJson& obj, const ConfigSource& src);
  void pruneLlmSources();

  NativeUiConfig& cfg_;
  std::vector<ConfigSource>& sources_;
  std::vector<ConfigDiagnostic>& diags_;
  std::unordered_set<std::string> disabled_rows_;
  bool platform_diag_done_ = false;
  bool saw_cua_win_offer_skill_ = false;
  bool saw_cua_win_timeout_ = false;
  std::optional<bool> ui_cua_block_input_;
  ConfigSource ui_cua_block_src_;
  std::optional<bool> cua_win_block_input_;
  ConfigSource cua_win_block_src_;
};

void ConfigMapper::unknownField(const ConfigSource& src, const std::string& path) {
  addDiagnostic(diags_, src, std::string(kConfigDiagUnsupportedField), path,
                "config field '" + path + "' is not supported by DSH-N and was ignored");
}

void ConfigMapper::invalidValue(const ConfigSource& src, const std::string& path, const std::string& detail) {
  addDiagnostic(diags_, src, std::string(kConfigDiagInvalidValue), path,
                "config value for '" + path + "' is invalid and was ignored", detail);
}

void ConfigMapper::platformSkipped(const std::string& rid, const ConfigSource& src) {
  if (platform_diag_done_) return;
  platform_diag_done_ = true;
  addDiagnostic(diags_, src, std::string(kConfigDiagPlatformSkipped), rid,
                "row '" + rid + "' is inactive on this platform and was ignored");
}

void ConfigMapper::taintPlugin(const std::string& rid) {
  if (rid == "ui-cua" || rid == "cua-windows") cfg_.plugins["computer-use"].enabled = false;
  else if (rid == "subagent") cfg_.plugins["subagent"].enabled = false;
  else if (rid == "web") cfg_.plugins["web-search"].enabled = false;
  else if (rid == "progress-updates") cfg_.progress_updates_disabled = true;
  else if (rid == "timeline-experimental") cfg_.plugins["timeline"].enabled = false;
  else if (rid == "agent-loop") cfg_.plugins["agent-loop"].enabled = false;
  else if (rid == "pwsh-sandbox" || rid == "bash-sandbox") cfg_.plugins["shell"].enabled = false;
  else if (rid == "cot-translation") cfg_.plugins["cot-translation"].enabled = false;
  else if (rid == "plugin-market") cfg_.plugins["plugin-market"].enabled = false;
}

void ConfigMapper::parseRetryPolicy(const OJson& v, RetryPolicyConfig& out, const ConfigSource& src, const std::string& base) {
  if (v.is_null()) return;
  if (!v.is_object()) {
    invalidValue(src, base, "retryPolicy must be a mapping");
    return;
  }
  for (auto it = v.begin(); it != v.end(); ++it) {
    const std::string& k = it.key();
    const OJson& x = it.value();
    if (k == "mode") {
      if (x.is_string()) {
        out.mode = x.get<std::string>();
        putSource(sources_, src, base + ".mode");
      }
    } else if (k == "maxRetries") {
      if (const auto n = asInt(x); n && *n >= 0) {
        out.max_retries = static_cast<int>(*n);
        putSource(sources_, src, base + ".maxRetries");
      }
    } else if (k == "retryableCodes") {
      if (x.is_array()) {
        out.retryable_codes.clear();
        for (const auto& c : x) {
          if (c.is_string() && !c.get_ref<const std::string&>().empty()) out.retryable_codes.push_back(c.get<std::string>());
        }
        putSource(sources_, src, base + ".retryableCodes");
      }
    } else if (k == "backoff") {
      if (!x.is_object()) {
        invalidValue(src, base + ".backoff", "backoff must be a mapping");
        continue;
      }
      for (auto bit = x.begin(); bit != x.end(); ++bit) {
        const std::string& bk = bit.key();
        if (bk == "initialDelayMs") {
          if (const auto n = asInt(bit.value()); n && *n > 0) {
            out.initial_delay_ms = static_cast<int>(*n);
            putSource(sources_, src, base + ".backoff." + bk);
          }
        } else if (bk == "maxDelayMs") {
          if (const auto n = asInt(bit.value()); n && *n > 0) {
            out.max_delay_ms = static_cast<int>(*n);
            putSource(sources_, src, base + ".backoff." + bk);
          }
        } else if (bk == "jitterRatio") {
          if (const auto d = asDouble(bit.value()); d.has_value()) {
            out.jitter_ratio = *d;
            putSource(sources_, src, base + ".backoff." + bk);
          }
        } else {
          unknownField(src, base + ".backoff." + bk);
        }
      }
    } else {
      unknownField(src, base + "." + k);
    }
  }
}

void ConfigMapper::parseCompat(const OJson& v, ModelRouteProfile& p, const ConfigSource& src, const std::string& base) {
  if (v.is_null()) return;
  if (!v.is_object()) {
    invalidValue(src, base, "compat must be a mapping");
    return;
  }
  for (auto it = v.begin(); it != v.end(); ++it) {
    const std::string& k = it.key();
    const OJson& x = it.value();
    if (k == "promptCacheKeyMode") {
      if (x.is_string()) {
        const std::string s = x.get<std::string>();
        if (s == "auto" || s == "enabled" || s == "disabled") {
          p.compat.prompt_cache_key_mode = s;
          putSource(sources_, src, base + ".promptCacheKeyMode");
        } else {
          invalidValue(src, base + ".promptCacheKeyMode", s);
        }
      }
    } else if (k == "requiresNonNullAssistantContent") {
      if (const auto b = asBool(x); b.has_value()) {
        p.compat.requires_non_null_assistant_content = *b;
        putSource(sources_, src, base + ".requiresNonNullAssistantContent");
      }
    } else if (k == "requiresToolsWithToolHistory") {
      if (const auto b = asBool(x); b.has_value()) {
        p.compat.requires_tools_with_tool_history = *b;
        putSource(sources_, src, base + ".requiresToolsWithToolHistory");
      }
    } else if (k == "thinkingFormat") {
      if (x.is_string() && !x.get_ref<const std::string&>().empty()) {
        p.thinking_format = x.get<std::string>();
        putSource(sources_, src, base + ".thinkingFormat");
      }
    } else {
      unknownField(src, base + "." + k);
    }
  }
}

ModelDefinition ConfigMapper::parsePiModel(const OJson& m, const ConfigSource& src, const std::string& base) {
  ModelDefinition md;
  if (!m.is_object()) {
    invalidValue(src, base, "model entry must be a mapping");
    return md;
  }
  if (m.contains("id")) md.id = scalarText(m["id"]);
  const std::string prefix = base + "." + (md.id.empty() ? std::string("?") : md.id);
  for (auto it = m.begin(); it != m.end(); ++it) {
    const std::string& k = it.key();
    const OJson& x = it.value();
    if (k == "id") {
      putSource(sources_, src, prefix + ".id");
    } else if (k == "name") {
      md.name = scalarText(x);
      putSource(sources_, src, prefix + ".name");
    } else if (k == "contextWindow") {
      if (const auto n = asInt(x); n.has_value()) {
        md.context_window = *n;
        putSource(sources_, src, prefix + ".contextWindow");
      }
    } else if (k == "maxTokens") {
      if (const auto n = asInt(x); n.has_value()) {
        md.max_tokens = static_cast<int>(*n);
        putSource(sources_, src, prefix + ".maxTokens");
      }
    } else if (k == "input" || k == "inputModalities") {
      if (x.is_array()) {
        md.input_modalities.clear();
        for (const auto& mod : x) {
          if (mod.is_string() && !mod.get_ref<const std::string&>().empty()) md.input_modalities.push_back(mod.get<std::string>());
        }
        putSource(sources_, src, prefix + "." + k);
      }
    } else if (k == "reasoningEfforts") {
      if (x.is_boolean() && !x.get<bool>()) {
        md.reasoning_efforts_specified = true;
        md.has_reasoning_efforts = false;
        md.reasoning_efforts.clear();
        putSource(sources_, src, prefix + ".reasoningEfforts");
      } else if (x.is_object()) {
        md.reasoning_efforts_specified = true;
        md.has_reasoning_efforts = true;
        md.reasoning_efforts.clear();
        for (auto e = x.begin(); e != x.end(); ++e) {
          const std::string wire = e.value().is_null() ? std::string() : scalarText(e.value());
          md.reasoning_efforts.emplace_back(e.key(), wire);
        }
        putSource(sources_, src, prefix + ".reasoningEfforts");
      }
    } else {
      unknownField(src, prefix + "." + k);
    }
  }
  if (!md.id.empty()) {
    if (md.name.empty()) md.name = md.id;
    sortReasoningEfforts(md.reasoning_efforts);
  }
  return md;
}

ModelDefinition ConfigMapper::parseDeepSeekModel(const OJson& m, const ConfigSource& src, const std::string& base) {
  ModelDefinition md;
  if (!m.is_object()) {
    invalidValue(src, base, "model entry must be a mapping");
    return md;
  }
  if (m.contains("id")) md.id = scalarText(m["id"]);
  const std::string prefix = base + "." + (md.id.empty() ? std::string("?") : md.id);
  for (auto it = m.begin(); it != m.end(); ++it) {
    const std::string& k = it.key();
    const OJson& x = it.value();
    if (k == "id") {
      putSource(sources_, src, prefix + ".id");
    } else if (k == "name") {
      md.name = scalarText(x);
      putSource(sources_, src, prefix + ".name");
    } else if (k == "contextWindow") {
      if (const auto n = asInt(x); n.has_value()) {
        md.context_window = *n;
        putSource(sources_, src, prefix + ".contextWindow");
      }
    } else if (k == "maxTokens") {
      if (const auto n = asInt(x); n.has_value()) {
        md.max_tokens = static_cast<int>(*n);
        putSource(sources_, src, prefix + ".maxTokens");
      }
    } else if (k == "inputModalities" || k == "input") {
      if (x.is_array()) {
        md.input_modalities.clear();
        for (const auto& mod : x) {
          if (mod.is_string() && !mod.get_ref<const std::string&>().empty()) md.input_modalities.push_back(mod.get<std::string>());
        }
        putSource(sources_, src, prefix + "." + k);
      }
    } else {
      unknownField(src, prefix + "." + k);
    }
  }
  if (!md.id.empty() && md.name.empty()) md.name = md.id;
  return md;
}

void ConfigMapper::applyFinalDisabled(const RowInfo& row) {
  if (!row.disabled.present) return;
  const std::string& rid = row.id;
  ConfigSource src = row.disabled.src;
  src.row_id = rid;
  const bool is_other_shell = rid == kOtherShellSectionId;
  if (row.disabled.is_js) {
    addDiagnostic(diags_, src, std::string(kConfigDiagUnsupportedJs), rid + ".disabled",
                  "!!js expression in '" + rid + ".disabled' cannot be evaluated by the native runtime; the row is treated as disabled",
                  row.disabled.js_source);
    disabled_rows_.insert(rid);
    taintPlugin(rid);
    return;
  }
  if (rid == "progress-updates") {
    if (row.disabled.value) cfg_.progress_updates_disabled = true;
    else cfg_.progress_updates_disabled = false;
    disabled_rows_.insert(rid);
    return;
  }
  if (rid == "pwsh-sandbox" || rid == "bash-sandbox") {
    if (is_other_shell) {
      platformSkipped(rid, src);
      return;
    }
    cfg_.plugins["shell"].enabled = !row.disabled.value;
    disabled_rows_.insert(rid);
    return;
  }
  if (rid == "ui-cua" || rid == "cua-windows") {
    cfg_.plugins["computer-use"].enabled = !row.disabled.value;
    disabled_rows_.insert(rid);
    return;
  }
  const bool plugin_row = rid == "subagent" || rid == "web" || rid == "timeline-experimental" || rid == "agent-loop" ||
                          rid == "cot-translation" || rid == "plugin-market";
  if (plugin_row) {
    const std::string pid = rid == "web" ? "web-search" : (rid == "timeline-experimental" ? "timeline" : rid);
    cfg_.plugins[pid].enabled = !row.disabled.value;
    disabled_rows_.insert(rid);
    return;
  }
  if (rid == "llm-pi-ai" || rid == "llm-deepseek") {
    if (row.disabled.value) {
      disabled_rows_.insert(rid);
      addDiagnostic(diags_, src, std::string(kConfigDiagUnsupportedOption), rid + ".disabled",
                    "DSH-N cannot disable the built-in '" + rid + "' adapter row; its configured routes are ignored");
    }
    return;
  }
  if (!isMappedRowId(rid)) return;
  if (row.disabled.value) {
    disabled_rows_.insert(rid);
    addDiagnostic(diags_, src, std::string(kConfigDiagUnsupportedOption), rid + ".disabled",
                  "disabled override on configuration-only row '" + rid + "' cannot be applied by DSH-N; its configuration is ignored");
  }
}

void ConfigMapper::applyPiProvider(const OJson& pv, const std::string& pid, const ConfigSource& src) {
  const std::string base = "llm-pi-ai.providers." + pid;
  if (!pv.is_object()) {
    invalidValue(src, base, "provider must be a mapping");
    return;
  }
  ModelRouteProfile p;
  p.provider_id = pid;
  p.display_name = pid;
  for (auto it = pv.begin(); it != pv.end(); ++it) {
    const std::string& k = it.key();
    const OJson& v = it.value();
    if (k == "displayName") {
      if (v.is_string() && !v.get_ref<const std::string&>().empty()) {
        p.display_name = v.get<std::string>();
        putSource(sources_, src, base + ".displayName");
      }
    } else if (k == "apiKeyEnv") {
      p.api_key_env = scalarText(v);
      putSource(sources_, src, base + ".apiKeyEnv");
    } else if (k == "api") {
      p.protocol = scalarText(v);
      // 只有显式且非空的 api: 才算协议覆盖；缺省协议在 upsert 时回退到兼容默认值
      p.api_explicit = !p.protocol.empty();
      putSource(sources_, src, base + ".api");
    } else if (k == "baseURL") {
      p.base_url = scalarText(v);
      putSource(sources_, src, base + ".baseURL");
    } else if (k == "requestImageMaxDimension") {
      const auto n = asInt(v);
      if (n && *n > 0 && *n <= (std::numeric_limits<int>::max)()) {
        p.request_image_max_dimension = static_cast<int>(*n);
        putSource(sources_, src, base + ".requestImageMaxDimension");
      }
    } else if (k == "models") {
      p.models_overridden = true;
      putSource(sources_, src, base + ".models");
      if (v.is_array()) {
        for (const auto& m : v) {
          ModelDefinition md = parsePiModel(m, src, base + ".models");
          if (!md.id.empty()) p.models.push_back(std::move(md));
        }
      }
    } else if (k == "retryPolicy") {
      p.retry_policy = RetryPolicyConfig{};
      putSource(sources_, src, base + ".retryPolicy");
      parseRetryPolicy(v, p.retry_policy, src, base + ".retryPolicy");
    } else if (k == "compat") {
      putSource(sources_, src, base + ".compat");
      parseCompat(v, p, src, base + ".compat");
    } else if (k == "headers") {
      if (!v.is_object()) {
        invalidValue(src, base + ".headers", "headers must be a mapping");
        continue;
      }
      for (auto hit = v.begin(); hit != v.end(); ++hit) {
        if (hit.value().is_structured()) {
          invalidValue(src, base + ".headers." + hit.key(), "header value must be a scalar");
          continue;
        }
        p.headers.emplace_back(hit.key(), scalarText(hit.value()));
        putSource(sources_, src, base + ".headers." + hit.key());
      }
    } else if (k == "modelOverrides") {
      if (!v.is_object()) {
        invalidValue(src, base + ".modelOverrides", "modelOverrides must be a mapping");
        continue;
      }
      for (auto mit = v.begin(); mit != v.end(); ++mit) {
        const std::string& mid = mit.key();
        const std::string obase = base + ".modelOverrides." + mid;
        if (!mit.value().is_object()) {
          invalidValue(src, obase, "model override must be a mapping");
          continue;
        }
        ModelOverride mo;
        for (auto oit = mit.value().begin(); oit != mit.value().end(); ++oit) {
          const std::string& ok = oit.key();
          const OJson& ov = oit.value();
          if (ok == "name") {
            mo.name = scalarText(ov);
            putSource(sources_, src, obase + ".name");
          } else if (ok == "contextWindow") {
            if (const auto n = asInt(ov); n && *n > 0) {
              mo.context_window = *n;
              putSource(sources_, src, obase + ".contextWindow");
            }
          } else if (ok == "maxTokens") {
            if (const auto n = asInt(ov); n && *n > 0) {
              mo.max_tokens = static_cast<int>(*n);
              putSource(sources_, src, obase + ".maxTokens");
            }
          } else if (ok == "input" || ok == "inputModalities") {
            if (ov.is_array()) {
              mo.input_modalities.clear();
              for (const auto& mod : ov) {
                if (mod.is_string() && !mod.get_ref<const std::string&>().empty()) mo.input_modalities.push_back(mod.get<std::string>());
              }
              putSource(sources_, src, obase + "." + ok);
            }
          } else if (ok == "reasoningEfforts") {
            if (ov.is_boolean() && !ov.get<bool>()) {
              mo.disable_reasoning = true;
              mo.reasoning_efforts_specified = false;
              mo.reasoning_efforts.clear();
              putSource(sources_, src, obase + ".reasoningEfforts");
            } else if (ov.is_object()) {
              mo.disable_reasoning = false;
              mo.reasoning_efforts_specified = true;
              mo.reasoning_efforts.clear();
              for (auto e = ov.begin(); e != ov.end(); ++e) {
                const std::string wire = e.value().is_null() ? std::string() : scalarText(e.value());
                mo.reasoning_efforts.emplace_back(e.key(), wire);
              }
              putSource(sources_, src, obase + ".reasoningEfforts");
            }
          } else {
            unknownField(src, obase + "." + ok);
          }
        }
        bool replaced = false;
        for (auto& existing_mo : p.model_overrides) {
          if (existing_mo.first == mid) {
            existing_mo.second = std::move(mo);
            replaced = true;
            break;
          }
        }
        if (!replaced) p.model_overrides.emplace_back(mid, std::move(mo));
      }
    } else if (k == "thinkingBudgets") {
      if (!v.is_object()) {
        invalidValue(src, base + ".thinkingBudgets", "thinkingBudgets must be a mapping");
        continue;
      }
      for (auto bit = v.begin(); bit != v.end(); ++bit) {
        const std::string& bk = bit.key();
        std::optional<int64_t>* slot = nullptr;
        if (bk == "minimal") slot = &p.thinking_budgets.minimal;
        else if (bk == "low") slot = &p.thinking_budgets.low;
        else if (bk == "medium") slot = &p.thinking_budgets.medium;
        else if (bk == "high") slot = &p.thinking_budgets.high;
        if (slot == nullptr) {
          unknownField(src, base + ".thinkingBudgets." + bk);
          continue;
        }
        if (const auto n = asInt(bit.value()); n && *n >= 0) {
          *slot = *n;
          putSource(sources_, src, base + ".thinkingBudgets." + bk);
        }
      }
    } else if (k == "cacheRetention") {
      const std::string s = scalarText(v);
      if (s == "none" || s == "short" || s == "long") {
        p.cache_retention = s;
        putSource(sources_, src, base + ".cacheRetention");
      } else {
        invalidValue(src, base + ".cacheRetention", s);
      }
    } else if (k == "transport") {
      const std::string s = scalarText(v);
      if (s == "sse" || s == "websocket" || s == "websocket-cached" || s == "auto") {
        p.transport = s;
        putSource(sources_, src, base + ".transport");
      } else {
        invalidValue(src, base + ".transport", s);
      }
    } else if (k == "timeoutMs") {
      if (const auto n = asInt(v); n && *n >= 0) {
        p.timeout_ms = *n;
        putSource(sources_, src, base + ".timeoutMs");
      }
    } else {
      unknownField(src, base + "." + k);
    }
  }
  upsertProviderProfile(cfg_.custom_providers, std::move(p));
}

nlohmann::json& ensureJsonObject(nlohmann::json& parent, const std::string& key) {
  if (!parent.contains(key) || !parent[key].is_object()) parent[key] = nlohmann::json::object();
  return parent[key];
}

void ConfigMapper::applyCuaWindows(const OJson& obj, const ConfigSource& src) {
  const std::string rid = "cua-windows";
  nlohmann::json& ccfg = ensurePluginConfig(cfg_, "computer-use");
  const auto put = [&](std::string key) { putSource(sources_, src, std::move(key)); };
  for (auto it = obj.begin(); it != obj.end(); ++it) {
    const std::string& k = it.key();
    const OJson& v = it.value();
    if (k == "offerSkill") {
      if (const auto b = asBool(v); b.has_value()) {
        ccfg["offer_skill"] = *b;
        saw_cua_win_offer_skill_ = true;
        put(rid + "." + k);
      }
    } else if (k == "approvalTimeoutMs") {
      if (v.is_boolean() && !v.get<bool>()) {
        ccfg["approval_timeout_ms"] = 0;
        saw_cua_win_timeout_ = true;
        put(rid + "." + k);
      } else if (const auto n = asInt(v); n && *n >= 0) {
        ccfg["approval_timeout_ms"] = *n;
        saw_cua_win_timeout_ = true;
        put(rid + "." + k);
      }
    } else if (k == "blockSystemInput") {
      if (const auto b = asBool(v); b.has_value()) {
        cua_win_block_input_ = *b;
        cua_win_block_src_ = src;
        cua_win_block_src_.row_id = rid;
        put(rid + "." + k);
      }
    } else if (k == "requireSystemInputApproval") {
      if (const auto b = asBool(v); b.has_value()) {
        ccfg["requireSystemInputApproval"] = *b;
        put(rid + "." + k);
      }
    } else if (k == "agentPreset") {
      if (v.is_boolean() && !v.get<bool>()) {
        ccfg["agentPreset"] = false;
        put(rid + "." + k);
      } else if (v.is_string() && !v.get_ref<const std::string&>().empty()) {
        ccfg["agentPreset"] = v.get<std::string>();
        put(rid + "." + k);
      }
    } else if (k == "recentActivityWindowMs") {
      if (v.is_string() && v.get_ref<const std::string&>() == "off") {
        ccfg["recentActivityWindowMs"] = "off";
        put(rid + "." + k);
      } else if (const auto n = asInt(v); n && *n >= 1) {
        ccfg["recentActivityWindowMs"] = *n;
        put(rid + "." + k);
      }
    } else if (k == "maxAppMatches" || k == "timeoutMs" || k == "maxClickHoldMs" || k == "dragDurationMs" ||
               k == "dragSteps" || k == "maxClipboardBytes") {
      if (const auto n = asInt(v); n && *n >= 0) {
        ccfg[k] = *n;
        put(rid + "." + k);
      }
    } else if (k == "maxElements") {
      if (const auto n = asInt(v); n && *n >= 0) {
        ccfg["max_elements"] = *n;
        put(rid + "." + k);
      }
    } else if (k == "maxDepth") {
      if (const auto n = asInt(v); n && *n >= 0) {
        ccfg["max_depth"] = *n;
        put(rid + "." + k);
      }
    } else if (k == "inputGap") {
      if (!v.is_object()) {
        invalidValue(src, rid + ".inputGap", "inputGap must be a mapping");
        continue;
      }
      nlohmann::json& gap = ensureJsonObject(ccfg, "inputGap");
      for (auto git = v.begin(); git != v.end(); ++git) {
        const std::string& gk = git.key();
        if (gk != "show" && gk != "activate" && gk != "useSystemInput") {
          unknownField(src, rid + ".inputGap." + gk);
          continue;
        }
        if (git.value().is_string() && git.value().get_ref<const std::string&>() == "off") {
          gap[gk] = "off";
          put(rid + ".inputGap." + gk);
          continue;
        }
        if (!git.value().is_object()) {
          invalidValue(src, rid + ".inputGap." + gk, "expected 'off' or a mapping");
          continue;
        }
        nlohmann::json& sub = ensureJsonObject(gap, gk);
        for (auto sit = git.value().begin(); sit != git.value().end(); ++sit) {
          const std::string& sk = sit.key();
          if (sk == "quietForMs" || sk == "maxWaitMs") {
            if (const auto n = asInt(sit.value()); n && *n >= 1) {
              sub[sk] = *n;
              put(rid + ".inputGap." + gk + "." + sk);
            }
          } else if (sk == "events") {
            if (sit.value().is_string()) {
              const std::string ev = sit.value().get<std::string>();
              if (ev == "keyboard" || ev == "all") {
                sub[sk] = ev;
                put(rid + ".inputGap." + gk + "." + sk);
              } else {
                invalidValue(src, rid + ".inputGap." + gk + "." + sk, ev);
              }
            }
          } else {
            unknownField(src, rid + ".inputGap." + gk + "." + sk);
          }
        }
      }
    } else if (k == "standaloneRunCode") {
      if (!v.is_object()) {
        invalidValue(src, rid + ".standaloneRunCode", "standaloneRunCode must be a mapping");
        continue;
      }
      nlohmann::json& root = ensureJsonObject(ccfg, "standaloneRunCode");
      for (auto sit = v.begin(); sit != v.end(); ++sit) {
        const std::string& sk = sit.key();
        if (sk != "runtime" && sk != "executor") {
          unknownField(src, rid + ".standaloneRunCode." + sk);
          continue;
        }
        if (!sit.value().is_object()) {
          invalidValue(src, rid + ".standaloneRunCode." + sk, "expected a mapping");
          continue;
        }
        nlohmann::json& sub = ensureJsonObject(root, sk);
        for (auto fit = sit.value().begin(); fit != sit.value().end(); ++fit) {
          const std::string& fk = fit.key();
          const OJson& fv = fit.value();
          if (fk == "timeoutMs" || fk == "maxTimeoutMs" || fk == "maxOutputBytes" ||
              fk == "maxSubCallsPerMinute" || fk == "maxParallelSubCalls") {
            if (const auto n = asInt(fv); n && *n >= 1) {
              sub[fk] = *n;
              put(rid + ".standaloneRunCode." + sk + "." + fk);
            }
          } else if (fv.is_structured()) {
            unknownField(src, rid + ".standaloneRunCode." + sk + "." + fk);
          } else {
            // 未知标量字段原样保留，供扩展字段无损回写
            sub[fk] = nlohmann::json(fv);
            put(rid + ".standaloneRunCode." + sk + "." + fk);
          }
        }
      }
    } else if (k == "screenshotTarget") {
      if (!v.is_object()) {
        invalidValue(src, rid + ".screenshotTarget", "screenshotTarget must be a mapping");
        continue;
      }
      nlohmann::json& target = ensureJsonObject(ccfg, "screenshotTarget");
      for (auto tit = v.begin(); tit != v.end(); ++tit) {
        const std::string& tk = tit.key();
        if (tk == "longEdge" || tk == "maxBytes") {
          if (const auto n = asInt(tit.value()); n && *n >= 1) {
            target[tk] = *n;
            put(rid + ".screenshotTarget." + tk);
          }
        } else {
          unknownField(src, rid + ".screenshotTarget." + tk);
        }
      }
    } else {
      unknownField(src, rid + "." + k);
    }
  }
}

void ConfigMapper::applyUiCua(const OJson& obj, const ConfigSource& src) {
  const std::string rid = "ui-cua";
  nlohmann::json& ccfg = ensurePluginConfig(cfg_, "computer-use");
  const auto put = [&](std::string key) { putSource(sources_, src, std::move(key)); };
  for (auto it = obj.begin(); it != obj.end(); ++it) {
    const std::string& k = it.key();
    const OJson& v = it.value();
    if (k == "enabled") {
      if (const auto b = asBool(v); b.has_value()) {
        cfg_.plugins["computer-use"].enabled = *b;
        put(rid + "." + k);
      }
    } else if (k == "blockSystemInput") {
      if (const auto b = asBool(v); b.has_value()) {
        ui_cua_block_input_ = *b;
        ui_cua_block_src_ = src;
        ui_cua_block_src_.row_id = rid;
        put(rid + "." + k);
      }
    } else if (k == "blockPreview") {
      if (const auto b = asBool(v); b.has_value()) {
        ccfg["block_preview"] = *b;
        put(rid + "." + k);
      }
    } else if (k == "blockAnimations") {
      if (const auto b = asBool(v); b.has_value()) {
        ccfg["block_animations"] = *b;
        put(rid + "." + k);
      }
    } else if (k == "offerSkill") {
      if (!saw_cua_win_offer_skill_) {
        if (const auto b = asBool(v); b.has_value()) {
          ccfg["offer_skill"] = *b;
          put(rid + "." + k);
        }
      }
    } else if (k == "approvalTimeoutMs") {
      if (!saw_cua_win_timeout_) {
        if (v.is_boolean() && !v.get<bool>()) {
          ccfg["approval_timeout_ms"] = 0;
          put(rid + "." + k);
        } else if (const auto n = asInt(v); n && *n >= 0) {
          ccfg["approval_timeout_ms"] = *n;
          put(rid + "." + k);
        }
      }
    } else {
      unknownField(src, rid + "." + k);
    }
  }
}

void ConfigMapper::applyModelSelection(const OJson& obj, const ConfigSource& src) {
  const std::string rid = "subagent-model-selection-settings";
  nlohmann::json& pcfg = ensurePluginConfig(cfg_, "subagent");
  const auto put = [&](std::string key) { putSource(sources_, src, std::move(key)); };
  for (auto it = obj.begin(); it != obj.end(); ++it) {
    const std::string& k = it.key();
    const OJson& v = it.value();
    if (k == "enabled") {
      if (const auto b = asBool(v); b.has_value()) {
        pcfg["allow_model_selection"] = *b;
        put(rid + "." + k);
      }
    } else if (k == "allowedModels") {
      nlohmann::json arr = nlohmann::json::array();
      if (v.is_array()) {
        for (size_t idx = 0; idx < v.size(); ++idx) {
          const OJson& item = v[idx];
          if (!item.is_object()) continue;
          const std::string prov = item.contains("provider") ? scalarText(item["provider"]) : std::string();
          const std::string mod = item.contains("model") ? scalarText(item["model"]) : std::string();
          for (auto iit = item.begin(); iit != item.end(); ++iit) {
            if (iit.key() != "provider" && iit.key() != "model") {
              unknownField(src, rid + ".allowedModels." + std::to_string(idx) + "." + iit.key());
            }
          }
          if (prov.empty() || mod.empty()) continue;
          const std::string combined = prov + "/" + mod;
          bool dup = false;
          for (const auto& x : arr) {
            if (x.is_string() && x.get_ref<const std::string&>() == combined) {
              dup = true;
              break;
            }
          }
          if (!dup) arr.push_back(combined);
        }
      }
      pcfg["allowed_models"] = arr;
      put(rid + "." + k);
    } else if (k == "defaultModel") {
      if (v.is_null() || (v.is_string() && (v.get_ref<const std::string&>().empty() || v.get_ref<const std::string&>() == "null" ||
                                             v.get_ref<const std::string&>() == "~"))) {
        pcfg.erase("default_model");
        std::erase_if(sources_, [&](const ConfigSource& s) { return s.key == rid + ".defaultModel"; });
        put(rid + "." + k);
      } else if (v.is_object()) {
        const std::string prov = v.contains("provider") ? scalarText(v["provider"]) : std::string();
        const std::string mod = v.contains("model") ? scalarText(v["model"]) : std::string();
        for (auto iit = v.begin(); iit != v.end(); ++iit) {
          if (iit.key() != "provider" && iit.key() != "model") unknownField(src, rid + ".defaultModel." + iit.key());
        }
        if (!prov.empty() && !mod.empty()) {
          pcfg["default_model"] = prov + "/" + mod;
          put(rid + "." + k);
        }
      } else {
        invalidValue(src, rid + ".defaultModel", "expected a mapping or null");
      }
    } else {
      unknownField(src, rid + "." + k);
    }
  }
}

void ConfigMapper::applyDeepSeek(const OJson& obj, const ConfigSource& src) {
  const std::string rid = "llm-deepseek";
  const auto put = [&](std::string key) { putSource(sources_, src, std::move(key)); };
  for (auto it = obj.begin(); it != obj.end(); ++it) {
    const std::string& k = it.key();
    const OJson& v = it.value();
    if (k == "baseURL") {
      cfg_.deepseek_base_url = scalarText(v);
      put(rid + "." + k);
    } else if (k == "models") {
      cfg_.deepseek_models.clear();
      cfg_.deepseek_models_overridden = true;
      std::erase_if(sources_, [&](const ConfigSource& s) { return s.key.starts_with("llm-deepseek.models."); });
      put(rid + "." + k);
      if (v.is_array()) {
        for (const auto& m : v) {
          ModelDefinition md = parseDeepSeekModel(m, src, rid + ".models");
          if (!md.id.empty()) cfg_.deepseek_models.push_back(std::move(md));
        }
      } else if (!v.is_null()) {
        invalidValue(src, rid + ".models", "models must be a sequence");
      }
    } else if (k == "retryPolicy") {
      cfg_.deepseek_retry_policy = RetryPolicyConfig{};
      put(rid + "." + k);
      parseRetryPolicy(v, cfg_.deepseek_retry_policy, src, rid + ".retryPolicy");
    } else {
      unknownField(src, rid + "." + k);
    }
  }
}

void ConfigMapper::pruneLlmSources() {
  std::erase_if(sources_, [&](const ConfigSource& s) {
    constexpr std::string_view kProv = "llm-pi-ai.providers.";
    if (s.key.starts_with(kProv)) {
      const std::string rest = s.key.substr(kProv.size());
      const size_t dot = rest.find('.');
      const std::string pid = dot == std::string::npos ? rest : rest.substr(0, dot);
      const ModelRouteProfile* found = nullptr;
      for (const auto& p : cfg_.custom_providers) {
        if (p.provider_id == pid) {
          found = &p;
          break;
        }
      }
      if (found == nullptr) return true;
      if (dot != std::string::npos) {
        const std::string sub = rest.substr(dot + 1);
        constexpr std::string_view kModels = "models.";
        if (sub.starts_with(kModels)) {
          const std::string mrest = sub.substr(kModels.size());
          bool ok = false;
          for (const auto& m : found->models) {
            if (mrest == m.id || mrest.starts_with(m.id + ".")) {
              ok = true;
              break;
            }
          }
          if (!ok) return true;
        }
      }
      return false;
    }
    constexpr std::string_view kDsModels = "llm-deepseek.models.";
    if (s.key.starts_with(kDsModels)) {
      const std::string mrest = s.key.substr(kDsModels.size());
      for (const auto& m : cfg_.deepseek_models) {
        if (mrest == m.id || mrest.starts_with(m.id + ".")) return false;
      }
      return true;
    }
    return false;
  });
}

void ConfigMapper::applyConfig(const ConfigFragment& frag) {
  const std::string& rid = frag.row_id;
  if (disabled_rows_.contains(rid)) return;
  ConfigSource src = frag.src;
  src.row_id = rid;
  if (rid == std::string(kOtherShellSectionId)) {
    platformSkipped(rid, src);
    return;
  }
  if (frag.js_expression) {
    addDiagnostic(diags_, src, std::string(kConfigDiagUnsupportedJs), rid + ".config",
                  "!!js expression in '" + rid + ".config' cannot be evaluated by the native runtime; the config was not applied",
                  frag.js_source);
    taintPlugin(rid);
    return;
  }
  const OJson& obj = frag.config;
  // 被消费字段子树内的 !!js：整段不应用，逐条诊断并停用受影响条目（不能求值就不猜测）
  std::vector<std::pair<std::string, std::string>> js_leaves;
  for (auto it = obj.begin(); it != obj.end(); ++it) {
    if (isConsumedConfigKey(rid, it.key())) collectJsLeaves(it.value(), it.key(), js_leaves);
  }
  if (!js_leaves.empty()) {
    for (const auto& [path, expr] : js_leaves) {
      addDiagnostic(diags_, src, std::string(kConfigDiagUnsupportedJs), rid + "." + path,
                    "!!js expression in consumed config field '" + rid + "." + path +
                        "' cannot be evaluated by the native runtime; the fragment was not applied",
                    expr);
    }
    taintPlugin(rid);
    return;
  }

  const auto put = [&](std::string key) { putSource(sources_, src, std::move(key)); };
  const auto diag = [&](std::string_view code, std::string path, std::string message, std::string detail = {}) {
    addDiagnostic(diags_, src, std::string(code), std::move(path), std::move(message), std::move(detail));
  };

  if (rid == "progress-updates") {
    for (auto it = obj.begin(); it != obj.end(); ++it) unknownField(src, rid + "." + it.key());
    return;
  }

  if (rid == "agent-default-model") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      const OJson& v = it.value();
      if (k == "provider" && v.is_string() && !v.get_ref<const std::string&>().empty()) {
        cfg_.default_provider = v.get<std::string>();
        put(rid + "." + k);
      } else if (k == "model" && v.is_string() && !v.get_ref<const std::string&>().empty()) {
        cfg_.default_model = v.get<std::string>();
        put(rid + "." + k);
      } else if (k == "reasoningEffort" && v.is_string() && !v.get_ref<const std::string&>().empty()) {
        cfg_.default_reasoning_effort = v.get<std::string>();
        put(rid + "." + k);
      } else if (k != "provider" && k != "model" && k != "reasoningEffort") {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "permission" || rid == "sandbox-policy") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "defaultPreset" || k == "mode") {
        if (it.value().is_string()) {
          const std::string s = it.value().get<std::string>();
          if (s == "read-only" || s == "workspace-write" || s == "danger-full-access") {
            cfg_.default_permission_mode = s;
            put(rid + "." + k);
          }
        }
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "agent-preset-registry") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k != "selectedDefault" && k != "default" && k != "defaultPreset") unknownField(src, rid + "." + k);
    }
    // 同一片段内 selectedDefault 优先；否则回退到旧键 default / defaultPreset
    if (obj.contains("selectedDefault") && !obj["selectedDefault"].is_null()) {
      const std::string s = scalarText(obj["selectedDefault"]);
      cfg_.default_agent_preset = (s == "creator") ? "cordis" : s;
      put(rid + ".selectedDefault");
    } else {
      for (const char* key : {"default", "defaultPreset"}) {
        if (obj.contains(key) && !obj[key].is_null()) {
          const std::string s = scalarText(obj[key]);
          cfg_.default_agent_preset = (s == "creator") ? "cordis" : s;
          put(rid + "." + key);
          break;
        }
      }
    }
    return;
  }

  if (rid == "ui-settings") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "enabled") {
        if (const auto b = asBool(it.value()); b.has_value()) {
          cfg_.show_code_work_view = *b;
          put(rid + "." + k);
        }
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "ui-conversation") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "busyEnter") {
        if (it.value().is_string()) {
          const std::string s = it.value().get<std::string>();
          if (s == "queue" || s == "steer") {
            cfg_.busy_enter_behavior = s;
            put(rid + "." + k);
          }
        }
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "locale" || rid == "ui-locale") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "preference") {
        if (it.value().is_string() && !it.value().get_ref<const std::string&>().empty()) {
          const std::string v = it.value().get<std::string>();
          if (v == "en" || v.starts_with("en-")) cfg_.language = "en-US";
          else if (v == "zh" || v.starts_with("zh-")) cfg_.language = "zh-CN";
          else cfg_.language = v;
          put(rid + "." + k);
        }
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "ui-chat") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      const OJson& v = it.value();
      const std::string s = scalarText(v);
      if (k == "transcriptView") {
        if (s == "compact" || s == "standard" || s == "detailed" || s == "verbose") {
          cfg_.step_display_mode = s;
          put(rid + "." + k);
        } else if (s == "normal" || s == "expanded") {
          cfg_.step_display_mode = "detailed";
          put(rid + "." + k);
        } else if (v.is_null() || s.empty() || s == "null" || s == "~") {
          cfg_.step_display_mode = "standard";
          put(rid + "." + k);
        }
      } else if (k == "performanceUsage") {
        cfg_.show_usage_stats = s != "compact";
        put(rid + "." + k);
      } else if (k == "collapseTiming") {
        if (s == "next-input" || s == "next_input") {
          cfg_.step_collapse_timing = "next_input";
          put(rid + "." + k);
        } else if (s == "completion" || s == "after-turn" || s == "after_turn") {
          cfg_.step_collapse_timing = "after_turn";
          put(rid + "." + k);
        }
      } else if (k == "foldedReplies") {
        if (s == "final" || s == "final-only" || s == "final_only") {
          cfg_.folded_replies = "final_only";
          put(rid + "." + k);
        } else if (s == "all") {
          cfg_.folded_replies = "all";
          put(rid + "." + k);
        }
      } else if (k == "linkOpening") {
        if (s == "sidebar" || s == "new-tab") {
          cfg_.link_opening = s;
          put(rid + "." + k);
        }
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "ui-theme") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      const OJson& v = it.value();
      if (k == "preference" && v.is_string()) {
        const std::string s = v.get<std::string>();
        if (s == "light" || s == "dark" || s == "system") {
          cfg_.theme_preference = s;
          if (s == "light") cfg_.dark_theme = false;
          else if (s == "dark") cfg_.dark_theme = true;
          put(rid + "." + k);
        }
      } else if (k == "fontSize") {
        if (const auto fs = asInt(v); fs && *fs >= 10 && *fs <= 22) {
          cfg_.font_size = std::to_string(*fs);
          put(rid + "." + k);
        }
      } else if (k == "codeFontSize") {
        if (const auto fs = asInt(v); fs && *fs >= 10 && *fs <= 16) {
          cfg_.code_font_size = static_cast<int>(*fs);
          put(rid + "." + k);
        }
      } else if (k == "terminalFontSize") {
        if (const auto fs = asInt(v); fs && *fs >= 10 && *fs <= 20) {
          cfg_.terminal_font_size = static_cast<int>(*fs);
          put(rid + "." + k);
        }
      } else if (k == "textFontFamily" || k == "codeFontFamily" || k == "terminalFontFamily") {
        const std::string s = scalarText(v);
        if (k == "textFontFamily") cfg_.text_font_family = s;
        else if (k == "codeFontFamily") cfg_.code_font_family = s;
        else cfg_.terminal_font_family = s;
        put(rid + "." + k);
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "action-cards" || rid == "session-log-deepseek") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "enabled") {
        const auto b = asBool(it.value());
        if (!b.has_value()) continue;
        if (rid == "action-cards") cfg_.action_cards_enabled = *b;
        else cfg_.session_log_upload_enabled = *b;
        put(rid + "." + k);
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "subagent") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "maxActiveSubagents") {
        if (const auto n = asInt(it.value()); n && *n >= 1) {
          ensurePluginConfig(cfg_, "subagent")["max_active"] = static_cast<int>(*n);
          put(rid + "." + k);
        }
      } else if (k == "maxDepth") {
        if (const auto n = asInt(it.value()); n && *n >= 0) {
          cfg_.max_subagent_depth = static_cast<int>(*n);
          ensurePluginConfig(cfg_, "subagent")["max_depth"] = static_cast<int>(*n);
          put(rid + "." + k);
        }
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "subagent-model-selection-settings") {
    applyModelSelection(obj, src);
    return;
  }

  if (rid == "web" || rid == "web-deepseek-api" || rid == "web-search-deepseek") {
    nlohmann::json& wcfg = ensurePluginConfig(cfg_, "web-search");
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      const OJson& v = it.value();
      const std::string s = scalarText(v);
      if (rid == "web") {
        if (k == "searchProvider" || k == "fetchProvider") {
          if (!v.is_null() && !s.empty()) {
            wcfg[k == "searchProvider" ? "search_provider" : "fetch_provider"] = s;
            put(rid + "." + k);
          }
        } else {
          unknownField(src, rid + "." + k);
        }
      } else if (rid == "web-deepseek-api") {
        if (k == "count") {
          if (const auto n = asInt(v); n && *n >= 1) {
            wcfg["result_count"] = static_cast<int>(*n);
            put(rid + "." + k);
          }
        } else if (k == "searchBilling" || k == "fetchBilling") {
          if (s == "auto" || s == "account" || s == "api-key") {
            wcfg[k == "searchBilling" ? "search_billing" : "fetch_billing"] = s;
            put(rid + "." + k);
          }
        } else if (k == "searchApiKeyEnv" || k == "fetchApiKeyEnv" || k == "searchBaseURL" || k == "fetchBaseURL") {
          if (!s.empty()) {
            const char* dst = k == "searchApiKeyEnv" ? "search_api_key_ref"
                              : k == "fetchApiKeyEnv" ? "fetch_api_key_ref"
                              : k == "searchBaseURL" ? "search_base_url"
                                                      : "fetch_base_url";
            wcfg[dst] = s;
            put(rid + "." + k);
          }
        } else {
          unknownField(src, rid + "." + k);
        }
      } else {
        if (k == "baseURL" || k == "apiKeyEnv") {
          if (!s.empty()) {
            wcfg[k == "baseURL" ? "base_url" : "api_key_ref"] = s;
            put(rid + "." + k);
          }
        } else if (k == "maxUses") {
          if (const auto n = asInt(v); n && *n >= 1) {
            wcfg["max_uses"] = static_cast<int>(*n);
            put(rid + "." + k);
          }
        } else {
          unknownField(src, rid + "." + k);
        }
      }
    }
    return;
  }

  if (rid == "agent-loop" || rid == "pwsh-sandbox" || rid == "bash-sandbox" || rid == "timeline-experimental") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      const OJson& v = it.value();
      if (rid == "agent-loop") {
        if (k == "maxParallelToolCalls") {
          if (const auto n = asInt(v); n && *n >= 1) {
            ensurePluginConfig(cfg_, "agent-loop")["max_parallel"] = static_cast<int>(*n);
            put(rid + "." + k);
          }
        } else {
          unknownField(src, rid + "." + k);
        }
      } else if (rid == "pwsh-sandbox" || rid == "bash-sandbox") {
        if (k == "timeoutMs" || k == "maxOutputBytes") {
          if (const auto n = asInt(v); n && *n > 0) {
            ensurePluginConfig(cfg_, "shell")[k == "timeoutMs" ? "timeout_ms" : "max_output_bytes"] = *n;
            put(rid + "." + k);
          }
        } else {
          unknownField(src, rid + "." + k);
        }
      } else {
        nlohmann::json& tcfg = ensurePluginConfig(cfg_, "timeline");
        if (k == "language") {
          if (!v.is_null() && !scalarText(v).empty()) {
            tcfg["language"] = scalarText(v);
            put(rid + "." + k);
          }
        } else if (k == "progressDecimals") {
          if (const auto n = asInt(v); n && *n >= 0 && *n <= 3) {
            tcfg["progress_decimals"] = static_cast<int>(*n);
            put(rid + "." + k);
          }
        } else if (k == "segmentedProgress") {
          if (const auto b = asBool(v); b.has_value()) {
            tcfg["segmented_progress"] = *b;
            put(rid + "." + k);
          }
        } else if (k == "allowTodo") {
          if (const auto b = asBool(v); b.has_value()) {
            tcfg["replace_todo"] = !*b;
            put(rid + "." + k);
          }
        } else if (k == "autoOpenSidebar") {
          if (const auto b = asBool(v); b.has_value()) {
            tcfg["auto_open_sidebar"] = *b;
            put(rid + "." + k);
          }
        } else if (k == "reminderIterations") {
          if (const auto n = asInt(v); n && *n >= 1) {
            tcfg["reminder_iterations"] = *n;
            put(rid + "." + k);
          }
        } else if (k == "reportsEnabled") {
          if (const auto b = asBool(v); b.has_value()) {
            tcfg["reports_enabled"] = *b;
            put(rid + "." + k);
          }
        } else {
          unknownField(src, rid + "." + k);
        }
      }
    }
    return;
  }

  if (rid == "cot-translation") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      const OJson& v = it.value();
      const std::string s = scalarText(v);
      if (k == "provider") {
        if (!v.is_null() && !s.empty()) {
          ensurePluginConfig(cfg_, "cot-translation")["provider"] = s;
          put(rid + "." + k);
        }
      } else if (k == "targetLanguage") {
        if (!v.is_null() && !s.empty()) {
          ensurePluginConfig(cfg_, "cot-translation")["target_language"] =
              s == "zh" ? "zh-CN" : (s == "en-US" ? "en" : s);
          put(rid + "." + k);
        }
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "cua-windows") {
    applyCuaWindows(obj, src);
    return;
  }

  if (rid == "ui-cua") {
    applyUiCua(obj, src);
    return;
  }

  if (rid == "plugin-market") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "indexes") {
        nlohmann::json arr = nlohmann::json::array();
        if (it.value().is_array()) {
          for (const auto& x : it.value()) {
            if (x.is_string() && !x.get_ref<const std::string&>().empty()) arr.push_back(x.get<std::string>());
          }
        }
        ensurePluginConfig(cfg_, "plugin-market")["indexes"] = std::move(arr);
        put(rid + "." + k);
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "llm-deepseek") {
    applyDeepSeek(obj, src);
    return;
  }

  if (rid == "llm-pi-ai") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "providers") {
        const OJson& providers = it.value();
        if (providers.is_null()) continue;
        if (!providers.is_object()) {
          invalidValue(src, rid + ".providers", "providers must be a mapping");
          continue;
        }
        put(rid + ".providers");
        for (auto pit = providers.begin(); pit != providers.end(); ++pit) {
          applyPiProvider(pit.value(), pit.key(), src);
        }
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }
}

void ConfigMapper::run(const RowComposition& comp) {
  // 旧行为：配置中存在 ui-cua 段时预填跨端共享默认值（仅补缺省，不覆盖显式值）
  if (comp.rows.find("ui-cua") != comp.rows.end()) {
    auto& st = cfg_.plugins["computer-use"];
    if (!st.enabled.has_value()) st.enabled = kDefaultCuaEnabled;
    nlohmann::json& ccfg = ensurePluginConfig(cfg_, "computer-use");
    if (!ccfg.contains("block_system_input")) ccfg["block_system_input"] = true;
    if (!ccfg.contains("block_preview")) ccfg["block_preview"] = false;
    if (!ccfg.contains("block_animations")) ccfg["block_animations"] = false;
  }
  // disabled 以最终声明为准（rc.4 后写覆盖）。group 行自身始终启用（rc.4 Entry.disabled: group always enabled），
  // 但其 disabled 选项沿父链传给全部非 group 子孙行：任一祖先为 true / 不可求值 !!js，子行整体不生效。
  for (const auto& rid : comp.row_order) {
    const RowInfo& row = comp.rows.at(rid);
    if (row.is_group) {
      if (row.disabled.present && row.disabled.is_js) {
        ConfigSource src = row.disabled.src;
        src.row_id = rid;
        addDiagnostic(diags_, src, std::string(kConfigDiagUnsupportedJs), rid + ".disabled",
                      "!!js expression in group '" + rid + "' disabled cannot be evaluated; its child rows are treated as disabled",
                      row.disabled.js_source);
      }
      continue;
    }
    const RowInfo* disabled_parent = nullptr;
    std::string parent_id = row.parent_id;
    for (size_t depth = 0; !parent_id.empty() && depth <= comp.rows.size(); ++depth) {
      const auto parent = comp.rows.find(parent_id);
      if (parent == comp.rows.end()) break;
      const RowInfo& p = parent->second;
      if (p.is_group && p.disabled.present && (p.disabled.is_js || p.disabled.value)) {
        disabled_parent = &p;
        break;
      }
      parent_id = p.parent_id;
    }
    if (disabled_parent != nullptr) {
      // 父组停用优先于子行自己的 disabled:false；子行按停用处理并跳过配置覆写
      RowInfo effective = row;
      effective.disabled.present = true;
      effective.disabled.value = true;
      effective.disabled.is_js = false;
      effective.disabled.js_source.clear();
      effective.disabled.src = disabled_parent->disabled.src;
      applyFinalDisabled(effective);
      disabled_rows_.insert(rid);
    } else if (row.disabled.present) {
      applyFinalDisabled(row);
    }
  }
  for (const auto& frag : comp.fragments) applyConfig(frag);
  // blockSystemInput：ui-cua（UI 写入权威）优先，cua-windows 仅缺省兜底
  nlohmann::json& ccfg = ensurePluginConfig(cfg_, "computer-use");
  if (ui_cua_block_input_.has_value()) {
    ccfg["block_system_input"] = *ui_cua_block_input_;
    putSource(sources_, ui_cua_block_src_, "ui-cua.blockSystemInput");
    std::erase_if(sources_, [](const ConfigSource& s) { return s.key == "cua-windows.blockSystemInput"; });
  } else if (cua_win_block_input_.has_value()) {
    ccfg["block_system_input"] = *cua_win_block_input_;
    putSource(sources_, cua_win_block_src_, "cua-windows.blockSystemInput");
    std::erase_if(sources_, [](const ConfigSource& s) { return s.key == "ui-cua.blockSystemInput"; });
  }
  pruneLlmSources();
}

RowInfo& ensureRow(RowComposition& comp, const std::string& id, const ConfigSource& src) {
  auto it = comp.rows.find(id);
  if (it != comp.rows.end()) return it->second;
  RowInfo row;
  row.id = id;
  row.origin = src;
  row.origin.row_id = id;
  auto [inserted, ok] = comp.rows.emplace(id, std::move(row));
  (void)ok;
  comp.row_order.push_back(id);
  return inserted->second;
}

// 受限的 disabled: !!js 求值：只支持平台/架构常量、字符串/布尔字面量、比较与逻辑运算，
// 足以正确判定 rc.4 官方层（如 cua.patch.yml）的平台门控，不执行任意 JS。
namespace disabled_js {
struct Value {
  bool is_bool = false;
  bool b = false;
  std::string s;
};
struct Parser {
  std::string_view src;
  size_t pos = 0;
  bool ok = true;

  void ws() {
    while (pos < src.size() && (src[pos] == ' ' || src[pos] == '\t' || src[pos] == '\n' || src[pos] == '\r')) ++pos;
  }
  bool eat(std::string_view token) {
    ws();
    if (src.substr(pos, token.size()) == token) {
      pos += token.size();
      return true;
    }
    return false;
  }
  std::optional<Value> parseOr() {
    auto left = parseAnd();
    if (!left) return std::nullopt;
    while (ok) {
      const size_t save = pos;
      if (!eat("||")) { pos = save; break; }
      auto right = parseAnd();
      if (!right) return std::nullopt;
      left = Value{true, truthy(*left) || truthy(*right), {}};
    }
    return left;
  }
  std::optional<Value> parseAnd() {
    auto left = parseUnary();
    if (!left) return std::nullopt;
    while (ok) {
      const size_t save = pos;
      if (!eat("&&")) { pos = save; break; }
      auto right = parseUnary();
      if (!right) return std::nullopt;
      left = Value{true, truthy(*left) && truthy(*right), {}};
    }
    return left;
  }
  std::optional<Value> parseUnary() {
    if (eat("!")) {
      auto v = parseUnary();
      if (!v) return std::nullopt;
      return Value{true, !truthy(*v), {}};
    }
    return parseCompare();
  }
  std::optional<Value> parseCompare() {
    auto left = parsePrimary();
    if (!left) return std::nullopt;
    ws();
    static constexpr const char* ops[] = {"===", "!==", "==", "!="};
    for (const char* op : ops) {
      if (src.substr(pos, std::strlen(op)) != op) continue;
      pos += std::strlen(op);
      auto right = parsePrimary();
      if (!right) return std::nullopt;
      const bool equal = scalar(*left) == scalar(*right);
      return Value{true, std::string_view(op).starts_with("!=") ? !equal : equal, {}};
    }
    return left;
  }
  std::optional<Value> parsePrimary() {
    ws();
    if (pos >= src.size()) return std::nullopt;
    if (src[pos] == '(') {
      ++pos;
      auto v = parseOr();
      if (!v || !eat(")")) return std::nullopt;
      return v;
    }
    if (src[pos] == '\'' || src[pos] == '"') {
      const char quote = src[pos++];
      std::string out;
      while (pos < src.size() && src[pos] != quote) {
        if (src[pos] == '\\' && pos + 1 < src.size()) ++pos;
        out.push_back(src[pos++]);
      }
      if (pos >= src.size()) return std::nullopt;
      ++pos;
      return Value{false, false, out};
    }
    size_t start = pos;
    while (pos < src.size() && (std::isalnum(static_cast<unsigned char>(src[pos])) || src[pos] == '_' || src[pos] == '.')) ++pos;
    if (pos == start) return std::nullopt;
    const std::string_view ident = src.substr(start, pos - start);
    if (ident == "true") return Value{true, true, {}};
    if (ident == "false") return Value{true, false, {}};
    if (ident == "process.platform") {
#if defined(_WIN32)
      return Value{false, false, "win32"};
#elif defined(__APPLE__)
      return Value{false, false, "darwin"};
#else
      return Value{false, false, "linux"};
#endif
    }
    if (ident == "process.arch") {
#if defined(_M_ARM64) || defined(__aarch64__)
      return Value{false, false, "arm64"};
#else
      return Value{false, false, "x64"};
#endif
    }
    return std::nullopt;
  }
  static bool truthy(const Value& v) { return v.is_bool ? v.b : !v.s.empty(); }
  static std::string scalar(const Value& v) { return v.is_bool ? (v.b ? "true" : "false") : v.s; }
};
}  // namespace disabled_js

std::optional<bool> evaluateDisabledJs(const std::string& expr) {
  disabled_js::Parser p{expr, 0, true};
  auto v = p.parseOr();
  p.ws();
  if (!v || !p.ok || p.pos != expr.size()) return std::nullopt;
  return disabled_js::Parser::truthy(*v);
}

void applyDisabledValue(RowInfo& row, const OJson& v, const ConfigSource& src, std::vector<ConfigDiagnostic>& diags) {
  ConfigSource s = src;
  s.row_id = row.id;
  if (isJsExpr(v)) {
    row.disabled.present = true;
    row.disabled.src = s;
    row.disabled.js_source = v["__jsExpr"].get<std::string>();
    if (const auto evaluated = evaluateDisabledJs(row.disabled.js_source); evaluated.has_value()) {
      row.disabled.value = *evaluated;
      row.disabled.is_js = false;
    } else {
      row.disabled.value = true;  // 无法求值：按停用拒绝
      row.disabled.is_js = true;
    }
    return;
  }
  if (const auto b = asBool(v); b.has_value()) {
    row.disabled.present = true;
    row.disabled.value = *b;
    row.disabled.is_js = false;
    row.disabled.js_source.clear();
    row.disabled.src = s;
    return;
  }
  if (v.is_null()) {
    row.disabled.present = true;
    row.disabled.value = false;
    row.disabled.is_js = false;
    row.disabled.js_source.clear();
    row.disabled.src = s;
    return;
  }
  addDiagnostic(diags, s, std::string(kConfigDiagPatchInvalid), row.id + ".disabled",
                "disabled must be a boolean or a !!js expression");
}

void assignInsertIdsInList(OJson& list,
                           std::unordered_set<std::string>& used,
                           uint64_t& next_id);

// rc.4 group config 数组覆盖是整体替换：先卸载该 group 的整个旧子树（行、子行与已累积的配置片段），再挂载新数组。
void removeGroupChildren(RowComposition& comp, const std::string& group_id) {
  std::unordered_set<std::string> removed;
  std::vector<std::string> stack{group_id};
  while (!stack.empty()) {
    const std::string pid = stack.back();
    stack.pop_back();
    for (const auto& rid : comp.row_order) {
      const auto it = comp.rows.find(rid);
      if (it != comp.rows.end() && it->second.parent_id == pid && removed.insert(rid).second) stack.push_back(rid);
    }
  }
  if (removed.empty()) return;
  comp.removed_child_ids.insert(removed.begin(), removed.end());
  std::erase_if(comp.rows, [&](const auto& kv) { return removed.contains(kv.first); });
  std::erase_if(comp.row_order, [&](const std::string& id) { return removed.contains(id); });
  std::erase_if(comp.fragments, [&](const ConfigFragment& f) { return removed.contains(f.row_id); });
}

// 把一条 patch（id 定向覆盖或 insert 子项）应用到行组合：后写覆盖 disabled/name，config 片段按顺序累积。
// parent_id 仅对 insert 生效：group 的 config 子项与行内 insert 子项记录父行，供 disabled 传播。
void applyRowPatch(RowComposition& comp,
                   const OJson& patch,
                   const ConfigSource& src,
                   std::vector<ConfigDiagnostic>& diags,
                   bool is_insert,
                   const std::string& loc,
                   const std::string& parent_id) {
  if (!patch.is_object()) {
    addDiagnostic(diags, src, std::string(kConfigDiagPatchInvalid), loc, "patch entry must be a mapping");
    return;
  }
  const auto id_it = patch.find("id");
  if (id_it == patch.end() || !id_it->is_string() || id_it->get_ref<const std::string&>().empty()) {
    addDiagnostic(diags, src, std::string(kConfigDiagPatchInvalid), loc + ".id",
                  "patch entry requires a non-empty string id");
    return;
  }
  const std::string id = id_it->get<std::string>();
  auto existing = comp.rows.find(id);
  if (!is_insert && existing == comp.rows.end() && comp.removed_child_ids.contains(id)) return;
  if (is_insert) comp.removed_child_ids.erase(id);
  if (!is_insert && existing != comp.rows.end()) {
    const auto name_it = patch.find("name");
    if (name_it != patch.end() && name_it->is_string()) {
      const std::string nm = name_it->get<std::string>();
      if (!nm.empty() && existing->second.has_name && existing->second.name != nm) {
        addDiagnostic(diags, src, std::string(kConfigDiagPatchNameMismatch), id,
                      "patch name '" + nm + "' does not match row '" + id + "' name '" + existing->second.name +
                          "'; patch skipped");
        return;
      }
    }
  }
  RowInfo& row = ensureRow(comp, id, src);
  if (is_insert) row.parent_id = parent_id;
  ConfigSource row_src = src;
  row_src.row_id = id;
  const auto name_it = patch.find("name");
  if (name_it != patch.end() && name_it->is_string()) {
    if (is_insert || !row.has_name) {
      row.has_name = true;
      row.name = name_it->get<std::string>();
    }
  }
  for (auto it = patch.begin(); it != patch.end(); ++it) {
    const std::string& key = it.key();
    if (key == "id" || key == "insert" || key == "name" || key == "config" || key == "disabled" || key == "group") continue;
    if (isMappedRowId(id)) {
      addDiagnostic(diags, row_src, std::string(kConfigDiagUnsupportedOption), id + "." + key,
                    "patch option '" + key + "' on row '" + id + "' is not supported by DSH-N and was ignored");
    }
  }
  // 先记录本行 disabled（group 行也要），后续覆盖 disabled:false 才能真正解除组禁用
  const auto dit = patch.find("disabled");
  if (dit != patch.end()) applyDisabledValue(row, *dit, row_src, diags);
  // rc.4 的 group 是行自身属性：insert 设置、后续覆盖未声明 group 时沿用既有值
  if (patch.contains("group") && patch["group"].is_boolean()) row.is_group = patch["group"].get<bool>();
  if (row.is_group) {
    auto cit = patch.find("config");
    if (cit != patch.end() && cit->is_array()) {
      // rc.4：group 的 config 数组赋值先卸载旧子树整体替换，再执行 ensureIds 并逐项挂载新子项
      removeGroupChildren(comp, id);
      OJson configured = *cit;
      assignInsertIdsInList(configured, comp.used_ids, comp.next_auto_id);
      for (size_t j = 0; j < configured.size(); ++j) {
        applyRowPatch(comp, configured[j], row_src, diags, true,
                      loc + ".config[" + std::to_string(j) + "]", id);
      }
    }
    return;
  }
  const auto cit = patch.find("config");
  if (cit != patch.end() && !cit->is_null()) {
    if (isJsExpr(*cit)) {
      ConfigFragment f;
      f.row_id = id;
      f.src = row_src;
      f.from_insert = is_insert;
      f.js_expression = true;
      f.js_source = (*cit)["__jsExpr"].get<std::string>();
      comp.fragments.push_back(std::move(f));
    } else if (cit->is_object()) {
      ConfigFragment f;
      f.row_id = id;
      f.src = row_src;
      f.from_insert = is_insert;
      f.config = *cit;
      comp.fragments.push_back(std::move(f));
    } else {
      addDiagnostic(diags, row_src, std::string(kConfigDiagPatchInvalid), id + ".config",
                    "config must be a mapping");
    }
  }
}

// JS 真值语义：null/false/空串/0 视为缺省 id，其余值（含非空字符串、数字、对象/数组）保留给后续校验
bool isTruthyPatchValue(const OJson& v) {
  if (v.is_null()) return false;
  if (v.is_boolean()) return v.get<bool>();
  if (v.is_string()) return !v.get_ref<const std::string&>().empty();
  if (v.is_number_integer()) return v.get<int64_t>() != 0;
  if (v.is_number_unsigned()) return v.get<uint64_t>() != 0;
  if (v.is_number_float()) return v.get<double>() != 0.0;
  return true;  // 对象（含 !!js）/数组在 JS 中为真；留给后续类型诊断
}

// 预收集各层显式声明的 id，保证自动生成 id 不会撞上任意层（含后续层）的显式 id
void collectDeclaredIds(const OJson& v, std::unordered_set<std::string>& used) {
  if (v.is_object()) {
    const auto id = v.find("id");
    if (id != v.end() && id->is_string() && !id->get_ref<const std::string&>().empty()) {
      used.insert(id->get<std::string>());
    }
    for (auto it = v.begin(); it != v.end(); ++it) collectDeclaredIds(it.value(), used);
  } else if (v.is_array()) {
    for (const auto& item : v) collectDeclaredIds(item, used);
  }
}

// rc.4 ensureInsertIds：为 insert 列表及其 group config 子项中省略 id 的条目补稳定唯一 id
void assignInsertIdsInList(OJson& list,
                           std::unordered_set<std::string>& used,
                           uint64_t& next_id) {
  if (!list.is_array()) return;
  for (auto& entry : list) {
    if (!entry.is_object()) continue;
    const auto id = entry.find("id");
    if (id == entry.end() || !isTruthyPatchValue(*id)) {
      std::string generated;
      do {
        generated = "dsh-auto-" + std::to_string(next_id++);
      } while (used.contains(generated));
      used.insert(generated);
      entry["id"] = generated;
    }
    const auto group = entry.find("group");
    const auto config = entry.find("config");
    if (group != entry.end() && group->is_boolean() && group->get<bool>() && config != entry.end() &&
        config->is_array()) {
      assignInsertIdsInList(*config, used, next_id);
    }
  }
}

void assignPatchInsertIds(OJson& patch,
                          std::unordered_set<std::string>& used,
                          uint64_t& next_id) {
  if (!patch.is_object()) return;
  const auto ins = patch.find("insert");
  if (ins != patch.end() && ins->is_array()) assignInsertIdsInList(*ins, used, next_id);
}

void handlePatch(RowComposition& comp,
                 const OJson& patch,
                 const ConfigSource& src,
                 std::vector<ConfigDiagnostic>& diags,
                 const std::string& loc) {
  if (!patch.is_object()) {
    addDiagnostic(diags, src, std::string(kConfigDiagPatchInvalid), loc, "patch entry must be a mapping");
    return;
  }
  const auto ins = patch.find("insert");
  if (ins != patch.end()) {
    if (!ins->is_array()) {
      addDiagnostic(diags, src, std::string(kConfigDiagPatchInvalid), loc + ".insert",
                    "insert must be a sequence of entries");
      return;
    }
    const auto id_it = patch.find("id");
    if (id_it != patch.end() && isTruthyPatchValue(*id_it)) {
      // 行内 insert：向已有 group 行的 config 末尾追加子项；其余 rc.4 键（name/config/disabled）不参与
      if (!id_it->is_string()) {
        addDiagnostic(diags, src, std::string(kConfigDiagPatchInvalid), loc + ".id",
                      "inline insert requires a string target row id; insert skipped");
        return;
      }
      const std::string target_id = id_it->get<std::string>();
      ConfigSource row_src = src;
      row_src.row_id = target_id;
      const auto target = comp.rows.find(target_id);
      if (target == comp.rows.end()) {
        addDiagnostic(diags, row_src, std::string(kConfigDiagPatchInvalid), loc + ".id",
                      "patch insert: target row '" + target_id + "' not found; inline insert skipped");
        return;
      }
      if (!target->second.is_group) {
        addDiagnostic(diags, row_src, std::string(kConfigDiagPatchInvalid), loc + ".id",
                      "patch insert: target row '" + target_id + "' is not a group; inline insert skipped");
        return;
      }
      for (size_t j = 0; j < ins->size(); ++j) {
        applyRowPatch(comp, (*ins)[j], src, diags, true, loc + ".insert[" + std::to_string(j) + "]",
                      target_id);
      }
      return;
    }
    // 顶层匿名 insert：追加到根行集合
    for (size_t j = 0; j < ins->size(); ++j) {
      applyRowPatch(comp, (*ins)[j], src, diags, true, loc + ".insert[" + std::to_string(j) + "]",
                    std::string());
    }
    return;
  }
  applyRowPatch(comp, patch, src, diags, false, loc, std::string());
}

}  // namespace

Result<void> mergeCordisProfileLayers(const std::vector<CordisPatchLayer>& layers,
                                      NativeUiConfig& cfg,
                                      std::vector<ConfigSource>* out_sources,
                                      std::vector<ConfigDiagnostic>* out_diagnostics) {
  std::vector<ConfigSource> local_sources;
  std::vector<ConfigDiagnostic> local_diags;
  std::vector<ConfigSource>& sources = out_sources != nullptr ? *out_sources : local_sources;
  std::vector<ConfigDiagnostic>& diags = out_diagnostics != nullptr ? *out_diagnostics : local_diags;

  struct LoadedDoc {
    const CordisPatchLayer* layer;
    yaml::EntryYamlDocument doc;
  };
  std::vector<LoadedDoc> docs;
  docs.reserve(layers.size());
  for (const auto& layer : layers) {
    std::error_code ec;
    const bool exists = std::filesystem::exists(layer.path, ec);
    if (!exists) {
      if (layer.required) {
        return Error::make(ErrorDomain::Io, "CONFIG_PATCH_READ_FAILED",
                           "failed to read overlay " + layer.path.string() + ": file does not exist");
      }
      continue;  // 可选层缺失 = 空层
    }
    std::ifstream in(layer.path, std::ios::binary);
    if (!in.is_open()) {
      return Error::make(ErrorDomain::Io, "CONFIG_PATCH_READ_FAILED",
                         "failed to read patches " + layer.path.string());
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    if (in.bad()) {
      return Error::make(ErrorDomain::Io, "CONFIG_PATCH_READ_FAILED",
                         "failed to read patches " + layer.path.string());
    }
    auto doc = yaml::parseEntryYamlDocument(ss.str());
    if (!doc) {
      return Error::make(doc.error().domain, doc.error().code,
                         layer.label + " (" + layer.path.string() + "): " + doc.error().message);
    }
    docs.push_back({&layer, std::move(doc.value())});
  }

  // rc.4 ensureInsertIds / ensureIds：先收齐全部层显式 id，再按层序为省略 id 的 insert 与 group config 条目
  // 分配确定性唯一 id（insert 在应用前预分配；group config 在挂载时按目标是否 group 补分配）
  RowComposition comp;
  for (const auto& loaded : docs) collectDeclaredIds(loaded.doc.value, comp.used_ids);
  for (auto& loaded : docs) {
    const CordisPatchLayer& layer = *loaded.layer;
    auto& entries = loaded.doc.value;
    for (size_t i = 0; i < entries.size(); ++i) {
      assignPatchInsertIds(entries[i], comp.used_ids, comp.next_auto_id);
      ConfigSource src;
      src.layer = layer.label;
      src.kind = layer.kind;
      src.file = layer.path;
      src.patch_index = static_cast<int>(i);
      src.line = i < loaded.doc.entry_lines.size() ? loaded.doc.entry_lines[i] : 0;
      handlePatch(comp, entries[i], src, diags, "#patch[" + std::to_string(i) + "]");
    }
  }

  // 未知段（未被 DSH-N 映射、也不由 MCP/连接器解析器消费的行）显式诊断
  for (const auto& id : comp.row_order) {
    if (isMappedRowId(id) || isHandledElsewhereRowId(id)) continue;
    const auto it = comp.rows.find(id);
    if (it == comp.rows.end()) continue;
    addDiagnostic(diags, it->second.origin, std::string(kConfigDiagUnsupportedSection), id,
                  "config section '" + id + "' is not mapped by DSH-N and was ignored");
  }

  ConfigMapper mapper(cfg, sources, diags);
  mapper.run(comp);
  return Result<void>::success();
}

void upsertProviderProfile(std::vector<ModelRouteProfile>& list, ModelRouteProfile p) {
  if (p.provider_id.empty()) return;
  const bool name_was_default = p.display_name.empty() || p.display_name == p.provider_id;
  if (p.display_name.empty()) p.display_name = p.provider_id;
  const bool proto_was_empty = p.protocol.empty();
  if (p.protocol.empty()) p.protocol = "openai-completions";
  p.api_explicit = p.api_explicit && !proto_was_empty;
  for (auto& existing : list) {
    if (existing.provider_id != p.provider_id) continue;
    if (name_was_default && !existing.display_name.empty()) p.display_name = existing.display_name;
    if (proto_was_empty && !existing.protocol.empty()) {
      // 后续片段未声明 api: 时继承既有协议，并连同“是否显式覆盖”标记一起继承
      p.protocol = existing.protocol;
      p.api_explicit = existing.api_explicit;
    }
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
          if (next_m.context_window <= 0 && old_m.context_window > 0) next_m.context_window = old_m.context_window;
          if (next_m.max_tokens <= 0 && old_m.max_tokens > 0) next_m.max_tokens = old_m.max_tokens;
          if (next_m.input_modalities.empty() && !old_m.input_modalities.empty()) {
            next_m.input_modalities = old_m.input_modalities;
          }
          if (!next_m.reasoning_efforts_specified && !next_m.has_reasoning_efforts && next_m.reasoning_efforts.empty() &&
              (old_m.reasoning_efforts_specified || old_m.has_reasoning_efforts || !old_m.reasoning_efforts.empty())) {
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
    // rc.4 高级路由字段：片段未声明时继承既有值；声明了则覆盖或按键合并
    if (p.headers.empty()) {
      p.headers = existing.headers;
    } else if (!existing.headers.empty()) {
      auto merged = existing.headers;
      for (const auto& h : p.headers) {
        bool found = false;
        for (auto& e : merged) {
          if (e.first == h.first) {
            e.second = h.second;
            found = true;
            break;
          }
        }
        if (!found) merged.push_back(h);
      }
      p.headers = std::move(merged);
    }
    if (p.model_overrides.empty()) {
      p.model_overrides = existing.model_overrides;
    } else if (!existing.model_overrides.empty()) {
      auto merged = existing.model_overrides;
      for (auto& mo : p.model_overrides) {
        bool found = false;
        for (auto& e : merged) {
          if (e.first != mo.first) continue;
          ModelOverride& old = e.second;
          ModelOverride& next = mo.second;
          // 同 id 的覆盖片段未声明的字段继承旧值（与模型表合并规则一致）
          if (next.name.empty()) next.name = old.name;
          if (next.context_window <= 0) next.context_window = old.context_window;
          if (next.max_tokens <= 0) next.max_tokens = old.max_tokens;
          if (next.input_modalities.empty()) next.input_modalities = old.input_modalities;
          if (!next.disable_reasoning && !next.reasoning_efforts_specified && next.reasoning_efforts.empty()) {
            next.disable_reasoning = old.disable_reasoning;
            next.reasoning_efforts_specified = old.reasoning_efforts_specified;
            next.reasoning_efforts = old.reasoning_efforts;
          }
          e.second = std::move(next);
          found = true;
          break;
        }
        if (!found) merged.push_back(std::move(mo));
      }
      p.model_overrides = std::move(merged);
    }
    if (p.thinking_budgets.empty()) {
      p.thinking_budgets = existing.thinking_budgets;
    } else {
      if (!p.thinking_budgets.minimal) p.thinking_budgets.minimal = existing.thinking_budgets.minimal;
      if (!p.thinking_budgets.low) p.thinking_budgets.low = existing.thinking_budgets.low;
      if (!p.thinking_budgets.medium) p.thinking_budgets.medium = existing.thinking_budgets.medium;
      if (!p.thinking_budgets.high) p.thinking_budgets.high = existing.thinking_budgets.high;
    }
    if (p.cache_retention.empty()) p.cache_retention = existing.cache_retention;
    if (p.transport.empty()) p.transport = existing.transport;
    if (!p.timeout_ms.has_value()) p.timeout_ms = existing.timeout_ms;
    existing = std::move(p);
    return;
  }
  list.push_back(std::move(p));
}

}  // namespace dsh::compat
