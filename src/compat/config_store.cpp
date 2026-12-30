#include "compat/config_store.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/cordis_mcp_patch.h"
#include "compat/cordis_patch_sync.h"
#include "compat/cordis_profile_loader.h"
#include "compat/locks.h"
#include "compat/paths.h"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <unordered_set>
#include <utility>

namespace dsh::compat {

namespace {

// computer-use 的跨端共享配置键（含别名）；本地 config.json 不持久化，唯一来源为 cordis.patch.yml
constexpr std::string_view kCuaSharedConfigKeys[] = {
    "block_system_input", "block_preview", "block_animations", "approval_timeout_ms", "offer_skill",
    "progressive_disclosure", "blockSystemInput", "blockPreview", "blockAnimations", "approvalTimeoutMs",
    "offerSkill", "progressiveDisclosure",
    "requireSystemInputApproval", "agentPreset", "recentActivityWindowMs", "maxAppMatches", "timeoutMs",
    "maxElements", "maxDepth", "maxClickHoldMs", "dragDurationMs", "dragSteps", "inputGap", "standaloneRunCode",
    "maxClipboardBytes", "screenshotTarget",
    "max_elements", "max_depth", "max_app_matches", "timeout_ms", "max_click_hold_ms", "drag_duration_ms",
    "drag_steps"};

bool isSharedCuaConfigKey(std::string_view key) {
  for (const auto k : kCuaSharedConfigKeys) {
    if (k == key) return true;
  }
  return false;
}

struct OfficialPackageMapping {
  const char* plugin_id;
  const char* package_name;
};

constexpr OfficialPackageMapping kDesktopPackageInheritedPlugins[] = {
    {"connectors", "@deepseek-ai/dsh-client-ui-connectors"},
    {"feishu", "@deepseek-ai/dsh-feishu"},
    {"wecom", "@deepseek-ai/dsh-wecom"},
    {"dingtalk", "@deepseek-ai/dsh-dingtalk"},
    {"tencent-meeting", "@deepseek-ai/dsh-tencent-meeting"},
    {"notion", "@deepseek-ai/dsh-notion"},
    {"tencent-docs", "@deepseek-ai/dsh-tencent-docs"},
    {"linear", "@deepseek-ai/dsh-linear"},
};

// 重置归属 cordis.patch.yml 的公共字段为默认值，同时完整保留所有 DSH-N 独有配置与本地安装/开关状态
void resetSharedFieldsToDefaults(NativeUiConfig& cfg) {
  const NativeUiConfig def;
  cfg.dark_theme = def.dark_theme;
  cfg.language = def.language;
  cfg.font_size = def.font_size;
  cfg.code_font_size = def.code_font_size;
  cfg.terminal_font_size = def.terminal_font_size;
  cfg.text_font_family = def.text_font_family;
  cfg.code_font_family = def.code_font_family;
  cfg.terminal_font_family = def.terminal_font_family;
  cfg.busy_enter_behavior = def.busy_enter_behavior;
  cfg.link_opening = def.link_opening;
  cfg.show_usage_stats = def.show_usage_stats;
  cfg.action_cards_enabled = def.action_cards_enabled;
  cfg.progress_updates_disabled = def.progress_updates_disabled;
  cfg.include_harness_identity = def.include_harness_identity;
  cfg.include_runtime_context = def.include_runtime_context;
  cfg.tool_order = def.tool_order;
  cfg.tool_order_shape_invalid = def.tool_order_shape_invalid;
  cfg.agent_team_default_enabled = def.agent_team_default_enabled;
  cfg.session_log_upload_enabled = def.session_log_upload_enabled;
  cfg.max_subagent_depth = def.max_subagent_depth;
  cfg.show_code_work_view = def.show_code_work_view;
  cfg.theme_preference = def.theme_preference;
  cfg.step_display_mode = def.step_display_mode;
  cfg.step_collapse_timing = def.step_collapse_timing;
  cfg.folded_replies = def.folded_replies;
  cfg.default_provider = def.default_provider;
  cfg.default_model = def.default_model;
  cfg.default_reasoning_effort = def.default_reasoning_effort;
  cfg.auxiliary_model = def.auxiliary_model;
  cfg.auxiliary_tasks.clear();
  cfg.compaction_basic = def.compaction_basic;
  cfg.compaction_basic_valid = def.compaction_basic_valid;
  cfg.compaction_basic_error = def.compaction_basic_error;
  cfg.default_permission_mode = def.default_permission_mode;
  cfg.default_agent_preset = def.default_agent_preset;
  cfg.selected_agent_preset = def.selected_agent_preset;
  cfg.deployment_agent_preset = def.deployment_agent_preset;
  cfg.legacy_enabled = def.legacy_enabled;
  cfg.chat_enabled = def.chat_enabled;
  cfg.deepseek_base_url.clear();
  cfg.deepseek_models_overridden = false;
  cfg.deepseek_models.clear();
  cfg.deepseek_retry_policy = {};
  cfg.custom_providers.clear();
  cfg.mcp_servers.clear();
  for (auto it = cfg.plugins.begin(); it != cfg.plugins.end();) {
    if (isSharedCordisBasePluginId(it->first)) {
      it = cfg.plugins.erase(it);
    } else if (isSharedCordisConfigPluginId(it->first) || isSharedConnectorConfigSectionId(it->first)) {
      // 实验性共享配置插件与 7 个官方连接器：仅重置来自 cordis.patch.yml 的 config，保留本地 installed/enabled 决策
      it->second.config = nlohmann::json::object();
      ++it;
    } else if (it->first == "computer-use") {
      // ui-cua（4 项界面偏好）与 cua-windows（offerSkill / progressiveDisclosure / approvalTimeoutMs 等）均归属 cordis.patch.yml，重载前清除避免残留状态反向覆盖
      it->second.enabled.reset();
      if (it->second.config.is_object()) {
        for (const auto key : kCuaSharedConfigKeys) it->second.config.erase(std::string(key));
      }
      ++it;
    } else {
      ++it;
    }
  }
}

// 层序：profile -> home -> 启动器 --patch overlay（argv 顺序）。MCP 与官方连接器仍由各自解析器读取。
std::vector<CordisPatchLayer> buildSharedLayers(const std::filesystem::path& home_patch_path,
                                                const std::filesystem::path& desktop_patch_path,
                                                const std::vector<std::filesystem::path>& overlay_paths) {
  std::vector<CordisPatchLayer> layers;
  layers.push_back({ConfigLayerKind::Profile, "profile", desktop_patch_path, false});
  layers.push_back({ConfigLayerKind::Home, "home", home_patch_path, false});
  for (size_t i = 0; i < overlay_paths.size(); ++i) {
    layers.push_back({ConfigLayerKind::Overlay, "overlay[" + std::to_string(i) + "]", overlay_paths[i], true});
  }
  return layers;
}

void describeLayers(const std::vector<CordisPatchLayer>& layers, std::vector<ConfigLayerInfo>& out) {
  out.clear();
  out.reserve(layers.size());
  for (const auto& layer : layers) {
    ConfigLayerInfo info;
    info.kind = layer.kind;
    info.label = layer.label;
    info.path = layer.path;
    out.push_back(std::move(info));
  }
}

Result<void> loadSharedCordisLayers(const std::filesystem::path& home_patch_path,
                                    const std::filesystem::path& desktop_patch_path,
                                    const std::vector<std::filesystem::path>& overlay_paths,
                                    NativeUiConfig& cfg,
                                    std::unordered_set<std::string>* out_disabled_connectors,
                                    std::vector<ConfigSource>* out_sources = nullptr,
                                    std::vector<ConfigDiagnostic>* out_diagnostics = nullptr,
                                    std::vector<ConfigLayerInfo>* out_layers = nullptr) {
  const auto layers = buildSharedLayers(home_patch_path, desktop_patch_path, overlay_paths);
  if (out_layers != nullptr) describeLayers(layers, *out_layers);
  auto merged = mergeCordisProfileLayers(layers, cfg, out_sources, out_diagnostics);
  if (!merged) return merged.error();
  // 官方连接器与 MCP 的层叠语义由各自模块拥有：保持既有 home -> profile 读取顺序不变（见交付说明残余项）
  parseOfficialConnectorConfigsFromPatch(home_patch_path, cfg, out_disabled_connectors);
  parseOfficialConnectorConfigsFromPatch(desktop_patch_path, cfg, out_disabled_connectors);
  if (auto snap = loadLayeredMcpPatch(home_patch_path, desktop_patch_path); snap.ok()) {
    cfg.mcp_servers = std::move(snap.value().rows);
  }
  return Result<void>::success();
}

// 只读解析 $DSH_HOME/profiles/desktop/package.json（若存在）：
// 仅对 dsh-native/config.json 尚未记录本地决策（!has_value()）的 connectors 与 7 个官方连接器继承 installed/enabled
void inheritDesktopPackageJsonStateReadOnly(const std::filesystem::path& package_json_path,
                                            const std::unordered_set<std::string>& disabled_in_patch,
                                            NativeUiConfig& cfg) {
  std::error_code ec;
  if (package_json_path.empty() ||
      !std::filesystem::is_regular_file(toNativeLongPath(package_json_path), ec) || ec) {
    return;
  }
  std::ifstream in(toNativeLongPath(package_json_path), std::ios::binary);
  if (!in.is_open()) return;
  std::ostringstream ss;
  ss << in.rdbuf();

  nlohmann::json j;
  try {
    const std::string raw = ss.str();
    j = nlohmann::json::parse(utf::stripUtf8Bom(raw));
  } catch (...) {
    return;
  }
  if (!j.is_object()) return;

  std::unordered_set<std::string> bundles;
  if (j.contains("dsh") && j["dsh"].is_object() &&
      j["dsh"].contains("profile") && j["dsh"]["profile"].is_object() &&
      j["dsh"]["profile"].contains("bundles") && j["dsh"]["profile"]["bundles"].is_array()) {
    for (const auto& item : j["dsh"]["profile"]["bundles"]) {
      if (item.is_string() && !item.get_ref<const std::string&>().empty()) {
        bundles.insert(item.get<std::string>());
      }
    }
  }

  std::unordered_set<std::string> deps;
  if (j.contains("dependencies") && j["dependencies"].is_object()) {
    for (auto it = j["dependencies"].begin(); it != j["dependencies"].end(); ++it) {
      deps.insert(it.key());
    }
  }

  for (const auto& entry : kDesktopPackageInheritedPlugins) {
    const bool in_bundles = bundles.contains(entry.package_name);
    const bool in_deps = deps.contains(entry.package_name);
    if (!in_bundles && !in_deps) continue;

    auto& dst = cfg.plugins[entry.plugin_id];
    if (!dst.installed.has_value()) {
      dst.installed = true;
    }
    if (!dst.enabled.has_value()) {
      dst.enabled = in_bundles && !disabled_in_patch.contains(entry.plugin_id);
    }
  }
}

// 行级 revision：对默认值省略后的规范内容做 SHA-256，等价配置得到同一 revision。
nlohmann::json auxiliaryChoiceFacts(const AuxiliaryModelChoice& choice) {
  if (choice.kind == AuxiliaryModelChoiceKind::Exact) {
    return nlohmann::json{{"provider", choice.provider}, {"model", choice.model}};
  }
  switch (choice.kind) {
    case AuxiliaryModelChoiceKind::Automatic: return "automatic";
    case AuxiliaryModelChoiceKind::Primary: return "primary";
    case AuxiliaryModelChoiceKind::Auxiliary: return "auxiliary";
    default: return nullptr;
  }
}

nlohmann::json auxiliaryTaskFacts(const AuxiliaryModelTaskConfig* task) {
  nlohmann::json facts = nlohmann::json::object();
  if (!task) return facts;
  if (task->model.kind != AuxiliaryModelChoiceKind::Default) {
    facts["model"] = auxiliaryChoiceFacts(task->model);
  }
  if (task->reasoning_effort.has_value()) facts["reasoningEffort"] = *task->reasoning_effort;
  return facts;
}

std::string auxiliarySharedRevision(const AuxiliaryModelSharedConfig& shared) {
  nlohmann::json facts = nlohmann::json::object();
  if (shared.model.kind != AuxiliaryModelChoiceKind::Automatic) {
    facts["model"] = auxiliaryChoiceFacts(shared.model);
  }
  if (shared.reasoning_effort.has_value()) facts["reasoningEffort"] = *shared.reasoning_effort;
  if (shared.candidates_configured) {
    nlohmann::json candidates = nlohmann::json::array();
    for (const auto& candidate : shared.candidates) {
      candidates.push_back({{"provider", candidate.provider}, {"model", candidate.model}});
    }
    facts["candidates"] = std::move(candidates);
  }
  return crypto::sha256Hex(facts.dump());
}

std::string auxiliaryTaskRevision(const AuxiliaryModelTaskConfig* task) {
  return crypto::sha256Hex(auxiliaryTaskFacts(task).dump());
}

}  // namespace

ConfigStore::FileStamp ConfigStore::readFileStamp(const std::filesystem::path& path) {
  FileStamp stamp;
  std::error_code ec;
  const auto native = toNativeLongPath(path);
  if (path.empty() || !std::filesystem::is_regular_file(native, ec) || ec) {
    return stamp;
  }
  stamp.exists = true;
  stamp.mtime_ms = readFileMtimeMs(path);
  const uint64_t sz = std::filesystem::file_size(native, ec);
  if (!ec) stamp.file_size = sz;
  return stamp;
}

ConfigStore::ConfigStore(std::filesystem::path dsh_home, std::vector<std::filesystem::path> overlay_paths)
    : dsh_home_(std::move(dsh_home)),
      native_config_path_(nativeDataDir(dsh_home_) / "config.json"),
      home_cordis_patch_path_(dsh_home_ / "cordis.patch.yml"),
      cordis_patch_path_(dsh_home_ / "profiles" / "desktop" / "cordis.patch.yml"),
      desktop_package_json_path_(dsh_home_ / "profiles" / "desktop" / "package.json"),
      overlay_paths_(std::move(overlay_paths)) {}

void ConfigStore::setOverlayPaths(std::vector<std::filesystem::path> overlay_paths) {
  overlay_paths_ = std::move(overlay_paths);
}

const ConfigSource* ConfigResolution::sourceOf(std::string_view key) const noexcept {
  for (const auto& s : sources) {
    if (s.key == key) return &s;
  }
  return nullptr;
}

bool ConfigResolution::hasDiagnostic(std::string_view code) const noexcept {
  for (const auto& d : diagnostics) {
    if (d.code == code) return true;
  }
  return false;
}

bool ConfigResolution::hasDiagnostic(std::string_view code, std::string_view path) const noexcept {
  for (const auto& d : diagnostics) {
    if (d.code == code && d.path == path) return true;
  }
  return false;
}

void ConfigStore::mergeCordisProfileDefaults(NativeUiConfig& cfg) const {
  (void)loadSharedCordisLayers(home_cordis_patch_path_, cordis_patch_path_, overlay_paths_, cfg, nullptr);
}

ConfigResolution ConfigStore::lastResolution() const {
  std::scoped_lock lk(resolution_mu_);
  return last_resolution_;
}

AuxiliaryModelSettings ConfigStore::auxiliarySettings() const {
  AuxiliaryModelSettings out;
  std::scoped_lock lk(resolution_mu_);
  out.shared = last_resolution_.config.auxiliary_model;
  out.tasks = last_resolution_.config.auxiliary_tasks;
  return out;
}

std::string auxiliaryRowRevision(std::string_view ns,
                                 const AuxiliaryModelSharedConfig& shared,
                                 const AuxiliaryModelTaskConfig* task) {
  if (ns == "auxiliary-model") return auxiliarySharedRevision(shared);
  return auxiliaryTaskRevision(task);
}

AuxiliaryRowsSnapshot ConfigStore::auxiliaryRowsSnapshot() const {
  std::scoped_lock lk(resolution_mu_);
  AuxiliaryRowsSnapshot out;
  out.settings.shared = last_resolution_.config.auxiliary_model;
  out.settings.tasks = last_resolution_.config.auxiliary_tasks;
  out.shared_revision = auxiliarySharedRevision(out.settings.shared);
  for (const auto& [id, task] : out.settings.tasks) {
    out.task_revisions[id] = auxiliaryTaskRevision(&task);
  }
  return out;
}

Result<AuxiliaryWriteResult> ConfigStore::mutateAuxiliaryRow(std::string_view ns,
                                                             const AuxiliaryRowEdit& edit,
                                                             std::string_view expected_revision) const {
  const bool is_shared = ns == "auxiliary-model";
  const std::string task_prefix = "auxiliary-model-";
  const bool is_task = !is_shared && ns.starts_with(task_prefix) && ns.size() > task_prefix.size();
  if (!is_shared && !is_task) {
    return Error::make(ErrorDomain::Internal, "INVALID_AUXILIARY_NAMESPACE",
                       "Unknown auxiliary model row: " + std::string(ns));
  }
  if (edit.model && edit.reasoning_effort.has_value()) {
    return Error::make(ErrorDomain::Internal, "INVALID_AUXILIARY_EDIT",
                       "A model change clears reasoning effort and cannot set it in the same edit");
  }
  if (edit.clear_reasoning_effort && edit.reasoning_effort.has_value()) {
    return Error::make(ErrorDomain::Internal, "INVALID_AUXILIARY_EDIT",
                       "Reasoning effort cannot be set and cleared in the same edit");
  }
  if (edit.reasoning_effort.has_value() && edit.reasoning_effort->empty()) {
    return Error::make(ErrorDomain::Internal, "INVALID_AUXILIARY_EDIT",
                       "Reasoning effort must be a non-empty level");
  }
  if (!edit.model && !edit.reasoning_effort.has_value() && !edit.clear_reasoning_effort) {
    return Error::make(ErrorDomain::Internal, "INVALID_AUXILIARY_EDIT", "Auxiliary row edit is empty");
  }
  if (edit.model) {
    const auto kind = edit.model->kind;
    if (is_shared && kind != AuxiliaryModelChoiceKind::Automatic && kind != AuxiliaryModelChoiceKind::Exact) {
      return Error::make(ErrorDomain::Internal, "INVALID_AUXILIARY_EDIT",
                         "The shared auxiliary row accepts only Automatic or an exact model route");
    }
    if (is_task && kind == AuxiliaryModelChoiceKind::Automatic) {
      return Error::make(ErrorDomain::Internal, "INVALID_AUXILIARY_EDIT",
                         "Auxiliary task rows do not accept Automatic; choose auxiliary, primary, or an exact route");
    }
    if (kind == AuxiliaryModelChoiceKind::Exact &&
        (edit.model->provider.empty() || edit.model->model.empty())) {
      return Error::make(ErrorDomain::Internal, "INVALID_AUXILIARY_EDIT",
                         "An exact auxiliary model route needs a provider and model");
    }
  }

  std::scoped_lock lk(state_mu_);
  auto lock = FileLock::acquire(cordis_patch_path_, 30'000);
  if (!lock) return lock.error();

  // 锁内读最新磁盘行，校验 revision 后再写入，避免用陈旧快照覆盖其他任务或外部修改。
  NativeUiConfig before;
  auto loaded = loadSharedCordisLayers(home_cordis_patch_path_, cordis_patch_path_, overlay_paths_, before, nullptr);
  if (!loaded) return loaded.error();
  const auto* current_task = is_task ? [&]() -> const AuxiliaryModelTaskConfig* {
    const auto it = before.auxiliary_tasks.find(std::string(ns.substr(task_prefix.size())));
    return it == before.auxiliary_tasks.end() ? nullptr : &it->second;
  }() : nullptr;
  const std::string actual_revision =
      auxiliaryRowRevision(ns, before.auxiliary_model, current_task);
  if (actual_revision != expected_revision) {
    return Error::make(ErrorDomain::LockContention, "CONFLICT",
                       "Auxiliary model settings changed on disk; reload and retry");
  }

  NativeUiConfig next = before;
  if (is_shared) {
    if (edit.model) {
      next.auxiliary_model.model = *edit.model;
      // 换模型同时清掉该行等级，旧等级的兼容性不再约束新模型。
      next.auxiliary_model.reasoning_effort.reset();
    } else if (edit.clear_reasoning_effort) {
      next.auxiliary_model.reasoning_effort.reset();
    } else if (edit.reasoning_effort.has_value()) {
      next.auxiliary_model.reasoning_effort = *edit.reasoning_effort;
    }
  } else {
    const std::string task_id(ns.substr(task_prefix.size()));
    auto it = next.auxiliary_tasks.find(task_id);
    if (it == next.auxiliary_tasks.end()) it = next.auxiliary_tasks.emplace(task_id, AuxiliaryModelTaskConfig{}).first;
    AuxiliaryModelTaskConfig& task = it->second;
    if (edit.model) {
      task.model = *edit.model;
      task.reasoning_effort.reset();
    } else if (edit.clear_reasoning_effort) {
      task.reasoning_effort.reset();
    } else if (edit.reasoning_effort.has_value()) {
      task.reasoning_effort = *edit.reasoning_effort;
    }
    // 与任务声明默认完全相同的空行不落盘，重载后等价于未覆盖。
    if (task.model.kind == AuxiliaryModelChoiceKind::Default && !task.reasoning_effort.has_value()) {
      next.auxiliary_tasks.erase(task_id);
    }
  }

  auto synced = syncSharedSettingsToCordisPatch(cordis_patch_path_, next, before, /*patch_lock_held=*/true);
  if (!synced) return synced.error();

  // 写入后重读全量共享层，返回权威视图并刷新缓存与签名。
  resetSharedFieldsToDefaults(shared_baseline_);
  std::vector<ConfigSource> sources;
  std::vector<ConfigDiagnostic> diagnostics;
  std::vector<ConfigLayerInfo> layers;
  auto refreshed = loadSharedCordisLayers(home_cordis_patch_path_, cordis_patch_path_, overlay_paths_, shared_baseline_,
                                          nullptr, &sources, &diagnostics, &layers);
  if (!refreshed) {
    return Error::make(ErrorDomain::Io, "AUXILIARY_READBACK_FAILED",
                       "Auxiliary model settings were not confirmed after writing: " + refreshed.error().message);
  }
  has_shared_baseline_ = true;
  last_home_patch_stamp_ = readFileStamp(home_cordis_patch_path_);
  last_desktop_patch_stamp_ = readFileStamp(cordis_patch_path_);
  {
    std::scoped_lock rlk(resolution_mu_);
    last_resolution_.config.auxiliary_model = shared_baseline_.auxiliary_model;
    last_resolution_.config.auxiliary_tasks = shared_baseline_.auxiliary_tasks;
    last_resolution_.config.compaction_basic = shared_baseline_.compaction_basic;
    last_resolution_.config.compaction_basic_valid = shared_baseline_.compaction_basic_valid;
    last_resolution_.config.compaction_basic_error = shared_baseline_.compaction_basic_error;
    last_resolution_.layers = std::move(layers);
    last_resolution_.sources = std::move(sources);
    last_resolution_.diagnostics = std::move(diagnostics);
  }

  AuxiliaryWriteResult result;
  result.settings.shared = shared_baseline_.auxiliary_model;
  result.settings.tasks = shared_baseline_.auxiliary_tasks;
  result.row.ns = std::string(ns);
  if (is_shared) {
    result.row.model = result.settings.shared.model;
    result.row.reasoning_effort = result.settings.shared.reasoning_effort;
    result.row.revision = auxiliaryRowRevision(ns, result.settings.shared, nullptr);
  } else {
    const std::string task_id(ns.substr(task_prefix.size()));
    const auto it = result.settings.tasks.find(task_id);
    const AuxiliaryModelTaskConfig* task = it == result.settings.tasks.end() ? nullptr : &it->second;
    result.row.model = task ? task->model : AuxiliaryModelChoice{};
    result.row.reasoning_effort = task ? task->reasoning_effort : std::nullopt;
    result.row.revision = auxiliaryRowRevision(ns, result.settings.shared, task);
  }
  return result;
}

Result<NativeUiConfig> ConfigStore::load() const {
  auto resolved = resolve();
  if (!resolved) return resolved.error();
  return std::move(resolved.value().config);
}

Result<ConfigResolution> ConfigStore::resolve() const {
  ConfigResolution resolution;
  NativeUiConfig& cfg = resolution.config;
  // 1. 公共配置：profile -> home -> --patch overlays 逐键合并，保留逐键来源与诊断
  std::unordered_set<std::string> disabled_connectors;
  {
    std::scoped_lock lk(state_mu_);
    const FileStamp home_stamp = readFileStamp(home_cordis_patch_path_);
    const FileStamp desktop_stamp = readFileStamp(cordis_patch_path_);
    auto layer_res = loadSharedCordisLayers(home_cordis_patch_path_, cordis_patch_path_, overlay_paths_, cfg,
                                             &disabled_connectors, &resolution.sources, &resolution.diagnostics,
                                             &resolution.layers);
    if (!layer_res) return layer_res.error();
    shared_baseline_ = cfg;
    has_shared_baseline_ = true;
    last_home_patch_stamp_ = home_stamp;
    last_desktop_patch_stamp_ = desktop_stamp;
  }

  // 2. DSH-N 特有配置唯一来源：dsh-native/config.json（绝不读取或覆盖共享字段）
  std::error_code cfg_ec;
  const bool native_exists = std::filesystem::exists(toNativeLongPath(native_config_path_), cfg_ec);
  if (cfg_ec) {
    return Error::make(ErrorDomain::Io, "CONFIG_READ_FAILED",
                       "Cannot access dsh-native/config.json: " + cfg_ec.message());
  }
  std::ifstream in(toNativeLongPath(native_config_path_), std::ios::binary);
  if (native_exists && !in.is_open()) {
    return Error::make(ErrorDomain::Io, "CONFIG_READ_FAILED",
                       "Cannot open dsh-native/config.json for reading");
  }
  if (in.is_open()) {
    std::ostringstream ss;
    ss << in.rdbuf();
    if (in.bad()) {
      return Error::make(ErrorDomain::Io, "CONFIG_READ_FAILED", "I/O error reading dsh-native/config.json");
    }

    nlohmann::json j;
    try {
      const std::string raw = ss.str();
      j = nlohmann::json::parse(utf::stripUtf8Bom(raw));
    } catch (const std::exception& e) {
      return Error::make(ErrorDomain::Format, "CONFIG_PARSE_FAILED",
                         std::string("Invalid dsh-native/config.json: ") + e.what());
    }
    if (!j.is_object()) {
      return Error::make(ErrorDomain::Format, "CONFIG_PARSE_FAILED",
                         "Invalid dsh-native/config.json: root must be a JSON object");
    }

    auto getVal = [&](const char* camel, const char* snake, auto fallback) {
      using T = decltype(fallback);
      auto tryRead = [&](const char* k) -> std::optional<T> {
        if (!k || !j.contains(k) || j[k].is_null()) return std::nullopt;
        try {
          return j[k].get<T>();
        } catch (...) {
          return std::nullopt;
        }
      };
      if (auto v = tryRead(camel); v.has_value()) return *v;
      if (auto v = tryRead(snake); v.has_value()) return *v;
      return fallback;
    };

    cfg.tray_notice_shown = getVal("trayNoticeShown", "tray_notice_shown", cfg.tray_notice_shown);
    cfg.composer_preset_notice_dismissed =
        getVal("composerPresetNoticeDismissed", "composer_preset_notice_dismissed", cfg.composer_preset_notice_dismissed);
    cfg.worktree_use_branch_prefix =
        getVal("worktreeUseBranchPrefix", "worktree_use_branch_prefix", cfg.worktree_use_branch_prefix);
    cfg.update_config_error.clear();
    const bool has_channel_key = j.contains("updateChannel") || j.contains("update_channel");
    if (has_channel_key) {
      const auto& cv = j.contains("updateChannel") ? j["updateChannel"] : j["update_channel"];
      if (!cv.is_string()) {
        cfg.update_config_error = "channel";
      } else {
        const std::string ch = cv.get<std::string>();
        if (ch.empty() || ch == "stable" || ch == "develop" || ch == "nightly") {
          cfg.update_channel = ch;
        } else {
          cfg.update_config_error = "channel";
        }
      }
    }
    const bool has_unlock_key = j.contains("updateChannelUnlocked") || j.contains("update_channel_unlocked");
    if (has_unlock_key) {
      const auto& uv = j.contains("updateChannelUnlocked") ? j["updateChannelUnlocked"] : j["update_channel_unlocked"];
      if (!uv.is_boolean()) {
        if (cfg.update_config_error.empty()) cfg.update_config_error = "format";
      } else {
        cfg.update_channel_unlocked = uv.get<bool>();
      }
    }
    const bool has_mirror_key = j.contains("updateMirrorUrl") || j.contains("update_mirror_url");
    if (has_mirror_key) {
      const auto& mv = j.contains("updateMirrorUrl") ? j["updateMirrorUrl"] : j["update_mirror_url"];
      if (!mv.is_string()) {
        if (cfg.update_config_error.empty()) cfg.update_config_error = "format";
      } else {
        cfg.update_mirror_url = mv.get<std::string>();
      }
    }
    if (j.contains("customShortcuts") && j["customShortcuts"].is_object()) {
      for (auto it = j["customShortcuts"].begin(); it != j["customShortcuts"].end(); ++it) {
        if (it.value().is_string()) {
          cfg.custom_shortcuts[it.key()] = it.value().get<std::string>();
        }
      }
    }
    cfg.max_agent_steps = getVal("maxAgentSteps", "max_agent_steps", cfg.max_agent_steps);
    if (cfg.max_agent_steps < 0) cfg.max_agent_steps = 0;
    cfg.auto_compact_tokens = getVal("autoCompactTokens", "auto_compact_tokens", cfg.auto_compact_tokens);
    if (cfg.auto_compact_tokens < 0) cfg.auto_compact_tokens = 0;
    cfg.graphics_backend = getVal("graphicsBackend", "graphics_backend", cfg.graphics_backend);
    cfg.sidebar_width = getVal("sidebarWidth", "sidebar_width", cfg.sidebar_width);
    cfg.dock_width = getVal("dockWidth", "dock_width", cfg.dock_width);
    cfg.chat_content_width = getVal("chatContentWidth", "chat_content_width", cfg.chat_content_width);
    cfg.dock_visible = getVal("dockVisible", "dock_visible", cfg.dock_visible);
    cfg.sidebar_group_by = getVal("sidebarGroupBy", "sidebar_group_by", cfg.sidebar_group_by);
    if (cfg.sidebar_group_by != "workspace" && cfg.sidebar_group_by != "workspace-tree" &&
        cfg.sidebar_group_by != "flat" && !cfg.sidebar_group_by.starts_with("plugin:")) {
      cfg.sidebar_group_by = "workspace";
    }
    cfg.sidebar_order_by = getVal("sidebarOrderBy", "sidebar_order_by", cfg.sidebar_order_by);
    if (cfg.sidebar_order_by != "updated" && cfg.sidebar_order_by != "manual") {
      cfg.sidebar_order_by = "updated";
    }
    cfg.sidebar_group_view = getVal("sidebarGroupView", "sidebar_group_view", cfg.sidebar_group_view);
    if (cfg.sidebar_group_view != "tree" && cfg.sidebar_group_view != "drill") {
      cfg.sidebar_group_view = "tree";
    }
    cfg.sidebar_group_nested = getVal("sidebarGroupNested", "sidebar_group_nested", cfg.sidebar_group_nested);
    if (j.contains("sidebarGroupDrill") && j["sidebarGroupDrill"].is_object()) {
      for (auto it = j["sidebarGroupDrill"].begin(); it != j["sidebarGroupDrill"].end(); ++it) {
        if (it.value().is_string()) cfg.sidebar_group_drill[it.key()] = it.value().get<std::string>();
      }
    }
    if (j.contains("sidebarGroupCollapsed") && j["sidebarGroupCollapsed"].is_object()) {
      for (auto it = j["sidebarGroupCollapsed"].begin(); it != j["sidebarGroupCollapsed"].end(); ++it) {
        if (it.value().is_boolean()) cfg.sidebar_group_collapsed[it.key()] = it.value().get<bool>();
      }
    }
    if (j.contains("workspaceExpanded") && j["workspaceExpanded"].is_object()) {
      for (auto it = j["workspaceExpanded"].begin(); it != j["workspaceExpanded"].end(); ++it) {
        if (it.value().is_boolean()) {
          cfg.workspace_expanded[it.key()] = it.value().get<bool>();
        }
      }
    }
    if (j.contains("manualSessionOrders") && j["manualSessionOrders"].is_object()) {
      for (auto it = j["manualSessionOrders"].begin(); it != j["manualSessionOrders"].end(); ++it) {
        if (!it.value().is_array()) continue;
        std::vector<std::string> ids;
        for (const auto& sid : it.value()) {
          if (sid.is_string() && !sid.get_ref<const std::string&>().empty()) {
            ids.push_back(sid.get<std::string>());
          }
        }
        if (!ids.empty()) {
          cfg.manual_session_orders[it.key()] = std::move(ids);
        }
      }
    }
    if (j.contains("unpinnedSidebarPanels") && j["unpinnedSidebarPanels"].is_array()) {
      for (const auto& item : j["unpinnedSidebarPanels"]) {
        if (item.is_string() && !item.get_ref<const std::string&>().empty()) {
          cfg.unpinned_sidebar_panels.push_back(item.get<std::string>());
        }
      }
    }
    if (j.contains("pinnedSidebarPanels") && j["pinnedSidebarPanels"].is_array()) {
      for (const auto& item : j["pinnedSidebarPanels"]) {
        if (item.is_string() && !item.get_ref<const std::string&>().empty()) {
          cfg.pinned_sidebar_panels.push_back(item.get<std::string>());
        }
      }
    }
    if (j.contains("unreadSessionIds") && j["unreadSessionIds"].is_array()) {
      for (const auto& item : j["unreadSessionIds"]) {
        if (item.is_string() && !item.get_ref<const std::string&>().empty()) {
          cfg.unread_session_ids.push_back(item.get<std::string>());
        }
      }
    }

    if (j.contains("lspServers") && j["lspServers"].is_array()) {
      for (const auto& l : j["lspServers"]) {
        if (!l.is_object()) continue;
        LspServerConfig s;
        s.language_id = l.value("languageId", std::string{});
        s.command = l.value("command", std::string{});
        if (l.contains("args") && l["args"].is_array()) {
          for (const auto& a : l["args"]) {
            if (a.is_string()) s.args.push_back(a.get<std::string>());
          }
        }
        if (!s.language_id.empty() && !s.command.empty()) {
          cfg.lsp_servers.push_back(std::move(s));
        }
      }
    }

    if (j.contains("plugins") && j["plugins"].is_object()) {
      for (auto it = j["plugins"].begin(); it != j["plugins"].end(); ++it) {
        if (isSharedCordisBasePluginId(it.key()) || !it.value().is_object()) continue;
        auto& dst = cfg.plugins[it.key()];
        if (it.value().contains("installed") && it.value()["installed"].is_boolean()) {
          dst.installed = it.value()["installed"].get<bool>();
        }
        // computer-use 的 enabled 与跨端共享 ui-cua 键唯一归属 cordis.patch.yml，避免本地 config.json 反向覆盖
        if (it.key() != "computer-use" &&
            it.value().contains("enabled") && it.value()["enabled"].is_boolean()) {
          dst.enabled = it.value()["enabled"].get<bool>();
        }
        const bool shared_cfg_only =
            isSharedCordisConfigPluginId(it.key()) || isSharedConnectorConfigSectionId(it.key());
        if (!shared_cfg_only && it.value().contains("config") && it.value()["config"].is_object()) {
          if (it.key() == "computer-use") {
            if (!dst.config.is_object()) dst.config = nlohmann::json::object();
            for (auto cit = it.value()["config"].begin(); cit != it.value()["config"].end(); ++cit) {
              if (isSharedCuaConfigKey(cit.key())) {
                // 旧版 DSH-N 把跨端共享键以 snake_case（max_elements…）写在本地 config.json：
                // cordis.patch.yml 未给出的键沿用旧值（迁移），已给出的以共享层为准；camel 共享键仍只听 cordis patch。
                if (cit.key().find('_') == std::string::npos) continue;
                if (dst.config.is_object() && dst.config.contains(cit.key())) continue;
              }
              dst.config[cit.key()] = cit.value();
            }
          } else {
            dst.config = it.value()["config"];
          }
        }
      }
    }
  }

  // 3. 只读感知 profiles/desktop/package.json（仅填充尚未落盘本地决策的 connectors 与 7 个官方连接器）
  inheritDesktopPackageJsonStateReadOnly(desktop_package_json_path_, disabled_connectors, cfg);
  {
    std::scoped_lock rlk(resolution_mu_);
    last_resolution_ = resolution;
  }
  return resolution;
}

Result<McpPatchSnapshot> ConfigStore::loadMcpPatchSnapshot() const {
  std::scoped_lock lk(state_mu_);
  return loadLayeredMcpPatch(home_cordis_patch_path_, cordis_patch_path_);
}

Result<McpPatchSnapshot> ConfigStore::mutateMcpPatch(
    std::string_view expected_revision,
    std::function<Result<void>(std::vector<McpServerConfig>& rows)> mutator) const {
  if (!mutator) {
    return Error::make(ErrorDomain::Internal, "INVALID_MUTATOR", "MCP patch mutator must not be empty");
  }
  std::scoped_lock lk(state_mu_);

  auto lock = FileLock::acquire(cordis_patch_path_, 30'000);
  if (!lock) return lock.error();

  auto current_snap = loadLayeredMcpPatch(home_cordis_patch_path_, cordis_patch_path_);
  if (!current_snap) return current_snap.error();
  if (current_snap.value().revision != expected_revision) {
    return Error::make(ErrorDomain::LockContention, "CONFLICT",
                       "MCP configuration changed on disk; reload and retry");
  }

  auto mut_res = mutator(current_snap.value().rows);
  if (!mut_res) return mut_res.error();

  auto write_res = writeLayeredMcpPatch(home_cordis_patch_path_, cordis_patch_path_, current_snap.value().rows);
  if (!write_res) return write_res.error();

  auto next_snap = loadLayeredMcpPatch(home_cordis_patch_path_, cordis_patch_path_);
  if (!next_snap) return next_snap.error();

  // 同步刷新 shared_baseline_ 与双文件签名，确保自身写入不触发伪外部热重载
  resetSharedFieldsToDefaults(shared_baseline_);
  std::vector<ConfigSource> srcs;
  std::vector<ConfigDiagnostic> diags;
  std::vector<ConfigLayerInfo> layers;
  auto refreshed = loadSharedCordisLayers(home_cordis_patch_path_, cordis_patch_path_, overlay_paths_, shared_baseline_,
                                          nullptr, &srcs, &diags, &layers);
  shared_baseline_.mcp_servers = next_snap.value().rows;
  has_shared_baseline_ = true;
  last_home_patch_stamp_ = readFileStamp(home_cordis_patch_path_);
  last_desktop_patch_stamp_ = readFileStamp(cordis_patch_path_);
  if (refreshed) {
    std::scoped_lock rlk(resolution_mu_);
    // 本次只改动了 MCP 段：只更新 mcp_servers，保留 resolution 里来自本地 config.json 的 plugins/layout 等字段
    last_resolution_.config.mcp_servers = shared_baseline_.mcp_servers;
    last_resolution_.config.compaction_basic = shared_baseline_.compaction_basic;
    last_resolution_.config.compaction_basic_valid = shared_baseline_.compaction_basic_valid;
    last_resolution_.config.compaction_basic_error = shared_baseline_.compaction_basic_error;
    last_resolution_.layers = std::move(layers);
    last_resolution_.sources = std::move(srcs);
    last_resolution_.diagnostics = std::move(diags);
  }
  return next_snap;
}

Result<bool> ConfigStore::reloadSharedIfModified(NativeUiConfig& cfg) const {
  std::scoped_lock lk(state_mu_);
  const FileStamp home_stamp = readFileStamp(home_cordis_patch_path_);
  const FileStamp desktop_stamp = readFileStamp(cordis_patch_path_);
  if (has_shared_baseline_ &&
      home_stamp == last_home_patch_stamp_ &&
      desktop_stamp == last_desktop_patch_stamp_) {
    return false;
  }
  resetSharedFieldsToDefaults(cfg);
  std::vector<ConfigSource> srcs;
  std::vector<ConfigDiagnostic> diags;
  std::vector<ConfigLayerInfo> layers;
  auto refreshed = loadSharedCordisLayers(home_cordis_patch_path_, cordis_patch_path_, overlay_paths_, cfg, nullptr,
                                          &srcs, &diags, &layers);
  if (!refreshed) return refreshed.error();
  shared_baseline_ = cfg;
  has_shared_baseline_ = true;
  last_home_patch_stamp_ = home_stamp;
  last_desktop_patch_stamp_ = desktop_stamp;
  {
    std::scoped_lock rlk(resolution_mu_);
    last_resolution_.config = cfg;
    last_resolution_.layers = std::move(layers);
    last_resolution_.sources = std::move(srcs);
    last_resolution_.diagnostics = std::move(diags);
  }
  return true;
}

Result<void> ConfigStore::save(const NativeUiConfig& cfg) const {
  std::scoped_lock lk(state_mu_);

  // 1. 按脏段原位回写非 MCP 共享配置至 profiles/desktop/cordis.patch.yml（无共享变更时零写入）
  const bool had_baseline = has_shared_baseline_;
  const FileStamp pre_stamp = readFileStamp(cordis_patch_path_);
  const NativeUiConfig baseline = had_baseline ? shared_baseline_ : NativeUiConfig{};
  auto sync_res = syncSharedSettingsToCordisPatch(cordis_patch_path_, cfg, baseline);
  if (!sync_res) {
    return sync_res.error();
  }
  const bool written = sync_res.value();
  // 写后按磁盘实际共享层重新解析 compaction-basic：不能沿用调用方可能陈旧的 valid/error 瞬态字段，
  // 也不能只校验内存 raw（disabled:true、未知键等非 raw 标记仍可能让该行保持失效）。
  bool compaction_valid = baseline.compaction_basic_valid;
  std::string compaction_error = baseline.compaction_basic_error;
  CompactionBasicConfig compaction_raw = baseline.compaction_basic;
  if (written || !had_baseline) {
    NativeUiConfig post_shared;
    auto post_read = loadSharedCordisLayers(home_cordis_patch_path_, cordis_patch_path_, overlay_paths_,
                                             post_shared, nullptr);
    if (post_read.ok()) {
      compaction_valid = post_shared.compaction_basic_valid;
      compaction_error = post_shared.compaction_basic_error;
      compaction_raw = post_shared.compaction_basic;
    } else {
      // 共享层整体不可读时仍按调用方 raw 校验，不把未知状态伪报为 valid。
      const auto compaction_issues = validateCompactionBasicConfig(cfg.compaction_basic);
      compaction_valid = compaction_issues.empty();
      compaction_error = compaction_valid
          ? std::string()
          : std::string("compaction-basic configuration is invalid; automatic compaction is disabled");
      compaction_raw = cfg.compaction_basic;
    }
  }
  if (!had_baseline) {
    shared_baseline_ = cfg;
    has_shared_baseline_ = true;
    last_home_patch_stamp_ = readFileStamp(home_cordis_patch_path_);
    last_desktop_patch_stamp_ = readFileStamp(cordis_patch_path_);
  } else if (written) {
    const auto preserved_mcp = shared_baseline_.mcp_servers;
    shared_baseline_ = cfg;
    shared_baseline_.mcp_servers = preserved_mcp;
    // 仅当写前磁盘签名未被外部修改且本次确有写盘时推进签名，防止静默吞掉外部修改
    if (pre_stamp == last_desktop_patch_stamp_) {
      last_desktop_patch_stamp_ = readFileStamp(cordis_patch_path_);
    }
  }
  shared_baseline_.compaction_basic = compaction_raw;
  shared_baseline_.compaction_basic_valid = compaction_valid;
  shared_baseline_.compaction_basic_error = compaction_error;

  // 共享 patch 的成功保存立即反映到运行期快照（无需重新读盘）：辅助模型任务在下次请求读取新值
  {
    std::scoped_lock rlk(resolution_mu_);
    last_resolution_.config.auxiliary_model = cfg.auxiliary_model;
    last_resolution_.config.auxiliary_tasks = cfg.auxiliary_tasks;
    last_resolution_.config.compaction_basic = compaction_raw;
    last_resolution_.config.compaction_basic_valid = compaction_valid;
    last_resolution_.config.compaction_basic_error = compaction_error;
    last_resolution_.config.include_harness_identity = cfg.include_harness_identity;
    last_resolution_.config.include_runtime_context = cfg.include_runtime_context;
    last_resolution_.config.tool_order = cfg.tool_order;
    last_resolution_.config.tool_order_shape_invalid = cfg.tool_order_shape_invalid;
    last_resolution_.config.agent_team_default_enabled = cfg.agent_team_default_enabled;
  }

  // 2. 仅持久化 DSH-N 特有配置至 dsh-native/config.json（绝不重复落盘任何共享字段）
  auto lock = FileLock::acquire(native_config_path_, 5'000);
  if (!lock) return lock.error();

  nlohmann::json lsps = nlohmann::json::array();
  for (const auto& l : cfg.lsp_servers) {
    lsps.push_back({{"languageId", l.language_id}, {"command", l.command}, {"args", l.args}});
  }

  nlohmann::json plugins_obj = nlohmann::json::object();
  for (const auto& [pid, ps] : cfg.plugins) {
    if (isSharedCordisBasePluginId(pid)) continue;
    nlohmann::json entry = nlohmann::json::object();
    if (ps.installed.has_value()) entry["installed"] = *ps.installed;
    if (pid != "computer-use" && ps.enabled.has_value()) entry["enabled"] = *ps.enabled;
    const bool shared_cfg_only =
        isSharedCordisConfigPluginId(pid) || isSharedConnectorConfigSectionId(pid);
    if (!shared_cfg_only) {
      nlohmann::json local_cfg = ps.config.is_object() ? ps.config : nlohmann::json::object();
      if (pid == "computer-use") {
        // 跨端共享键唯一归属 cordis.patch.yml，本地 config.json 仅持久化沙盒/黑名单等原生独有字段
        for (const auto key : kCuaSharedConfigKeys) local_cfg.erase(std::string(key));
      }
      entry["config"] = std::move(local_cfg);
    } else if (entry.empty()) {
      continue;
    }
    plugins_obj[pid] = std::move(entry);
  }

  nlohmann::json shortcuts_obj = nlohmann::json::object();
  for (const auto& [cid, binding] : cfg.custom_shortcuts) {
    shortcuts_obj[cid] = binding;
  }

  nlohmann::json ws_exp_obj = nlohmann::json::object();
  for (const auto& [k, v] : cfg.workspace_expanded) {
    ws_exp_obj[k] = v;
  }

  nlohmann::json manual_orders_obj = nlohmann::json::object();
  for (const auto& [k, ids] : cfg.manual_session_orders) {
    if (!ids.empty()) manual_orders_obj[k] = ids;
  }

  nlohmann::json j = nlohmann::json::object();
  j["version"] = 1;
  j["trayNoticeShown"] = cfg.tray_notice_shown;
  j["composerPresetNoticeDismissed"] = cfg.composer_preset_notice_dismissed;
  j["worktreeUseBranchPrefix"] = cfg.worktree_use_branch_prefix;
  if (!cfg.update_channel.empty()) j["updateChannel"] = cfg.update_channel;
  if (cfg.update_channel_unlocked) j["updateChannelUnlocked"] = true;
  if (!cfg.update_mirror_url.empty()) j["updateMirrorUrl"] = cfg.update_mirror_url;
  j["customShortcuts"] = std::move(shortcuts_obj);
  j["maxAgentSteps"] = cfg.max_agent_steps;
  j["autoCompactTokens"] = cfg.auto_compact_tokens;
  j["graphicsBackend"] = cfg.graphics_backend;
  j["sidebarWidth"] = cfg.sidebar_width;
  j["dockWidth"] = cfg.dock_width;
  j["chatContentWidth"] = cfg.chat_content_width;
  j["dockVisible"] = cfg.dock_visible;
  nlohmann::json grp_drill_obj = nlohmann::json::object();
  for (const auto& [k, v] : cfg.sidebar_group_drill) {
    if (!v.empty()) grp_drill_obj[k] = v;
  }
  nlohmann::json grp_coll_obj = nlohmann::json::object();
  for (const auto& [k, v] : cfg.sidebar_group_collapsed) {
    grp_coll_obj[k] = v;
  }

  j["sidebarGroupBy"] = cfg.sidebar_group_by;
  j["sidebarOrderBy"] = cfg.sidebar_order_by;
  j["sidebarGroupView"] = cfg.sidebar_group_view;
  j["sidebarGroupNested"] = cfg.sidebar_group_nested;
  if (!grp_drill_obj.empty()) j["sidebarGroupDrill"] = std::move(grp_drill_obj);
  if (!grp_coll_obj.empty()) j["sidebarGroupCollapsed"] = std::move(grp_coll_obj);
  j["workspaceExpanded"] = std::move(ws_exp_obj);
  j["manualSessionOrders"] = std::move(manual_orders_obj);
  j["unpinnedSidebarPanels"] = cfg.unpinned_sidebar_panels;
  if (!cfg.pinned_sidebar_panels.empty()) j["pinnedSidebarPanels"] = cfg.pinned_sidebar_panels;
  if (!cfg.unread_session_ids.empty()) j["unreadSessionIds"] = cfg.unread_session_ids;
  if (!lsps.empty()) {
    j["lspServers"] = std::move(lsps);
  }
  j["plugins"] = std::move(plugins_obj);

  return writeFileAtomic(native_config_path_, j.dump(2) + "\n", false);
}

Result<void> ConfigStore::saveNativeUpdateFields(std::string_view channel, bool unlocked) const {
  std::scoped_lock lk(state_mu_);
  auto lock = FileLock::acquire(native_config_path_, 5'000);
  if (!lock) return lock.error();
  nlohmann::json j = nlohmann::json::object();
  std::error_code ec;
  const bool exists = std::filesystem::exists(toNativeLongPath(native_config_path_), ec);
  if (ec) {
    return Error::make(ErrorDomain::Io, "CONFIG_READ_FAILED",
                       "Cannot access dsh-native/config.json: " + ec.message());
  }
  if (exists) {
    std::ifstream in(toNativeLongPath(native_config_path_), std::ios::binary);
    if (!in.is_open()) {
      return Error::make(ErrorDomain::Io, "CONFIG_READ_FAILED",
                         "Cannot open dsh-native/config.json for reading");
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    try {
      const std::string raw = ss.str();
      j = nlohmann::json::parse(utf::stripUtf8Bom(raw));
    } catch (const std::exception& e) {
      return Error::make(ErrorDomain::Format, "CONFIG_PARSE_FAILED",
                         std::string("Invalid dsh-native/config.json: ") + e.what());
    }
    if (!j.is_object()) {
      return Error::make(ErrorDomain::Format, "CONFIG_PARSE_FAILED",
                         "Invalid dsh-native/config.json: root must be a JSON object");
    }
  } else {
    j["version"] = 1;
  }

  j.erase("update_channel");
  j.erase("update_channel_unlocked");
  if (!channel.empty()) j["updateChannel"] = std::string(channel);
  else j.erase("updateChannel");
  if (unlocked) j["updateChannelUnlocked"] = true;
  else j.erase("updateChannelUnlocked");

  return writeFileAtomic(native_config_path_, j.dump(2) + "\n", false);
}

}  // namespace dsh::compat
