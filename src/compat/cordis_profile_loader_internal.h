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

namespace dsh::compat::cordis_profile_loader_detail {

using OJson = nlohmann::ordered_json;

#ifdef _WIN32
constexpr std::string_view kShellSectionId = "pwsh-sandbox";
constexpr std::string_view kOtherShellSectionId = "bash-sandbox";
#else
constexpr std::string_view kShellSectionId = "bash-sandbox";
constexpr std::string_view kOtherShellSectionId = "pwsh-sandbox";
#endif

inline bool isJsExpr(const OJson& v) noexcept {
  return v.is_object() && v.contains("__jsExpr") && v["__jsExpr"].is_string();
}

inline std::string scalarText(const OJson& v) {
  if (v.is_string()) return v.get<std::string>();
  if (v.is_boolean()) return v.get<bool>() ? "true" : "false";
  if (v.is_number_integer()) return std::to_string(v.get<int64_t>());
  if (v.is_number_unsigned()) return std::to_string(v.get<uint64_t>());
  if (v.is_number_float()) return v.dump();
  return {};
}

inline std::optional<int64_t> asInt(const OJson& v) {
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

inline std::optional<double> asDouble(const OJson& v) {
  if (v.is_number()) return v.get<double>();
  if (!v.is_string()) return std::nullopt;
  const std::string s = v.get<std::string>();
  if (s.empty()) return std::nullopt;
  char* end = nullptr;
  const double d = std::strtod(s.c_str(), &end);
  if (!end || *end != '\0') return std::nullopt;
  return d;
}

inline std::optional<bool> asBool(const OJson& v) {
  if (v.is_boolean()) return v.get<bool>();
  if (v.is_string()) {
    const std::string s = v.get<std::string>();
    if (s == "true") return true;
    if (s == "false") return false;
  }
  return std::nullopt;
}

inline int reasoningEffortRank(std::string_view k) noexcept {
  if (k == "off") return 0;
  if (k == "minimal") return 1;
  if (k == "low") return 2;
  if (k == "medium") return 3;
  if (k == "high") return 4;
  if (k == "xhigh") return 5;
  if (k == "max") return 6;
  return 100;
}

inline void sortReasoningEfforts(std::vector<std::pair<std::string, std::string>>& efforts) {
  std::stable_sort(efforts.begin(), efforts.end(), [](const auto& a, const auto& b) {
    return reasoningEffortRank(a.first) < reasoningEffortRank(b.first);
  });
}

// 固定行集合：仅这些 id 会被映射到 DSH-N 配置；其余按未知段诊断。
inline bool isMappedRowId(std::string_view id) {
  static constexpr std::string_view kIds[] = {
      "progress-updates", "agent-default-model", "permission", "sandbox-policy", "agent-preset-registry", "ui-agent-preset",
      "ui-settings", "ui-conversation", "locale", "ui-locale", "ui-chat", "ui-theme", "action-cards",
      "session-log-deepseek", "subagent", "subagent-model-selection-settings", "web", "web-deepseek-api",
      "web-search-deepseek", "agent-loop", "pwsh-sandbox", "bash-sandbox", "timeline-experimental",
      "cot-translation", "cua-windows", "ui-cua", "plugin-market", "llm-deepseek", "llm-pi-ai",
      "compaction-basic", "system-prompt", "agent-team"};
  for (const auto k : kIds) if (k == id) return true;
  return id == "translator" || id == "auxiliary-model" || id.starts_with("auxiliary-model-");
}

inline bool isAuxiliaryTaskRowId(std::string_view id) {
  return id.starts_with("auxiliary-model-") && id.size() > std::string_view{"auxiliary-model-"}.size();
}

// 由其它子系统读取的行：官方连接器与 MCP 服务器（不进入普通设置映射，也不报未知段）。
inline bool isHandledElsewhereRowId(std::string_view id) {
  static constexpr std::string_view kIds[] = {"feishu", "wecom", "dingtalk", "tencent-meeting", "notion",
                                              "tencent-docs", "linear", "upstream-skills"};
  for (const auto k : kIds) if (k == id) return true;
  return id.starts_with("mcp-") || id.starts_with("mcp_");
}

// 会被 DSH-N 消费的行配置顶层键：用于在应用前检测被消费字段子树中的 !!js。
inline bool isConsumedConfigKey(const std::string& rid, std::string_view k) {
  if (rid == "compaction-basic") return true;
  if (rid == "system-prompt") return k == "includeHarnessIdentity" || k == "includeRuntimeContext" || k == "toolOrder";
  if (rid == "agent-team") return k == "defaultEnabled" || k == "maxTasks";
  if (rid == "agent-default-model") return k == "provider" || k == "model" || k == "reasoningEffort";
  if (rid == "permission" || rid == "sandbox-policy") return k == "defaultPreset" || k == "mode";
  if (rid == "agent-preset-registry")
    return k == "selectedDefault" || k == "default" || k == "defaultPreset" || k == "legacyEnabled";
  if (rid == "ui-agent-preset") return k == "chatEnabled";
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
    return k == "enabled" || k == "allowedModels" || k == "defaultModel" || k == "allowParentModel";
  if (rid == "web") return k == "searchProvider" || k == "fetchProvider";
  if (rid == "web-deepseek-api")
    return k == "count" || k == "searchBilling" || k == "fetchBilling" || k == "searchApiKeyEnv" ||
           k == "searchBaseURL" || k == "fetchApiKeyEnv" || k == "fetchBaseURL";
  if (rid == "web-search-deepseek") return k == "baseURL" || k == "apiKeyEnv" || k == "maxUses";
  if (rid == "agent-loop") return k == "maxParallelToolCalls";
  if (rid == "pwsh-sandbox" || rid == "bash-sandbox") return k == "timeoutMs" || k == "maxOutputBytes";
  if (rid == "timeline-experimental")
    return k == "language" || k == "progressDecimals" || k == "segmentedProgress" || k == "allowTodo" ||
           k == "autoOpenSidebar" || k == "reminderIterations" || k == "reportsEnabled" ||
           k == "reportReasoningEffort";
  if (rid == "cot-translation" || rid == "translator")
    return k == "provider" || k == "targetLanguage" || k == "llmTimeoutMs" || k == "llmMaxOutputTokens" ||
           k == "deepseekTimeoutMs" || k == "deepseekMaxOutputTokens";
  if (rid == "auxiliary-model")
    return k == "model" || k == "reasoningEffort" || k == "candidates";
  if (rid.starts_with("auxiliary-model-")) return k == "model" || k == "reasoningEffort";
  if (rid == "cua-windows")
    return k == "offerSkill" || k == "progressiveDisclosure" || k == "approvalTimeoutMs" || k == "blockSystemInput" ||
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

inline void addDiagnostic(std::vector<ConfigDiagnostic>& out,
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

inline void putSource(std::vector<ConfigSource>& out, ConfigSource src, std::string key) {
  src.key = key;
  for (auto& s : out) {
    if (s.key == key) {
      s = std::move(src);
      return;
    }
  }
  out.push_back(std::move(src));
}

inline PluginSavedState& ensurePlugin(NativeUiConfig& cfg, const std::string& pid) { return cfg.plugins[pid]; }

inline nlohmann::json& ensurePluginConfig(NativeUiConfig& cfg, const std::string& pid) {
  auto& st = cfg.plugins[pid];
  if (!st.config.is_object()) st.config = nlohmann::json::object();
  return st.config;
}

inline void collectJsLeaves(const OJson& v, const std::string& prefix, std::vector<std::pair<std::string, std::string>>& out) {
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
  bool is_group = false;      // group entry：后续行内 insert 可向其 config 追加子项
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
  // 被 group config 整体替换卸载的旧子行 id；后续非 insert override 不可把它们当根行复活（目标不存在即跳过）。
  std::unordered_set<std::string> removed_child_ids;
  uint64_t next_auto_id = 1;
};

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

// compaction-basic 行的严格解析：任一未知/非法键整行拒绝并停用自动压缩。
bool applyCompactionBasicConfigFragment(NativeUiConfig& cfg, std::vector<ConfigSource>& sources,
                                        std::vector<ConfigDiagnostic>& diags, const ConfigSource& src,
                                        const OJson& obj);

nlohmann::json& ensureJsonObject(nlohmann::json& parent, const std::string& key);

}  // namespace dsh::compat::cordis_profile_loader_detail
