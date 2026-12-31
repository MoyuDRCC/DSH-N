#include "compat/cordis_patch_sync.h"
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

}  // namespace

using namespace cordis_patch_detail;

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
                                             const NativeUiConfig& baseline,
                                             bool patch_lock_held) {
  // 1. 逐段判定共享配置脏标志：若全部未变则跳过磁盘写入，避免无意义覆写配置文件
  const bool dirty_ui_settings = (cfg.show_code_work_view != baseline.show_code_work_view);
  const bool dirty_prompt_include =
      (cfg.include_harness_identity != baseline.include_harness_identity ||
       cfg.include_runtime_context != baseline.include_runtime_context);
  const bool dirty_agent_team = (cfg.agent_team_default_enabled != baseline.agent_team_default_enabled);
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
  const bool dirty_preset =
      (cfg.selected_agent_preset != baseline.selected_agent_preset ||
       cfg.default_agent_preset != baseline.default_agent_preset || cfg.legacy_enabled != baseline.legacy_enabled);
  const bool dirty_chat = (cfg.chat_enabled != baseline.chat_enabled);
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
  const bool dirty_auxiliary =
      (cfg.auxiliary_model != baseline.auxiliary_model) || (cfg.auxiliary_tasks != baseline.auxiliary_tasks);
  const bool dirty_compaction = (cfg.compaction_basic != baseline.compaction_basic);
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
  const bool cua_block_input = cuaSharedBool(cfg, "block_system_input", false);
  const bool cua_block_preview = cuaSharedBool(cfg, "block_preview", false);
  const bool cua_block_animations = cuaSharedBool(cfg, "block_animations", false);
  const bool cua_offer_skill = cuaSharedBool(cfg, "offer_skill", true);
  const bool cua_progressive_disclosure = cuaSharedBool(cfg, "progressive_disclosure", true);
  const int64_t cua_approval_timeout_ms =
      std::clamp<int64_t>(cuaSharedInt64(cfg, "approval_timeout_ms", 30'000), 0, 2'147'483'647);
  // cua-windows 共享字段：UI 内部旧 snake 键与 camelCase 键归一后参与 dirty 判定
  const nlohmann::json cua_require_sys = cuaCfgJson(cfg, "requireSystemInputApproval", nullptr, true);
  // agentPreset：字符串保持程序运行时并原样写回，false 为全量原始工具开关，缺键不写
  auto cuaAgentPresetValue = [](const NativeUiConfig& c) -> std::optional<nlohmann::json> {
    const auto* st = findPluginState(c, "computer-use");
    if (!st || !st->config.is_object()) return std::nullopt;
    auto it = st->config.find("agentPreset");
    if (it == st->config.end()) return std::nullopt;
    if (it->is_string()) return *it;
    if (it->is_boolean() && !it->get<bool>()) return nlohmann::json(false);
    return std::nullopt;
  };
  const auto cua_agent_preset = cuaAgentPresetValue(cfg);
  const auto cua_agent_preset_base = cuaAgentPresetValue(baseline);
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
       cua_block_input != cuaSharedBool(baseline, "block_system_input", false) ||
       cua_block_preview != cuaSharedBool(baseline, "block_preview", false) ||
       cua_block_animations != cuaSharedBool(baseline, "block_animations", false));
  const bool dirty_cua_windows =
      (cua_offer_skill != cuaSharedBool(baseline, "offer_skill", true) ||
       cua_progressive_disclosure != cuaSharedBool(baseline, "progressive_disclosure", true) ||
       cua_approval_timeout_ms !=
           std::clamp<int64_t>(cuaSharedInt64(baseline, "approval_timeout_ms", 30'000), 0, 2'147'483'647) ||
       cuaValChanged("requireSystemInputApproval", nullptr, true) ||
       cua_agent_preset != cua_agent_preset_base ||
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
      dirty_ui_settings || dirty_prompt_include || dirty_agent_team ||
      dirty_ui_chat || dirty_ui_theme || dirty_ui_conv || dirty_locale ||
      dirty_action_cards || dirty_session_log || dirty_default_model || dirty_preset || dirty_chat ||
      dirty_permission || dirty_deepseek || dirty_providers ||
      dirty_subagent || dirty_web || dirty_cot || dirty_market ||
      dirty_agent_loop || dirty_shell || dirty_timeline || dirty_auxiliary || dirty_compaction || dirty_ui_cua ||
      dirty_cua_windows;
  if (!any_dirty) {
    return false;
  }

  std::optional<FileLock> lock;
  if (!patch_lock_held) {
    auto acquired = FileLock::acquire(desktop_patch_path, 5'000);
    if (!acquired) return acquired.error();
    lock.emplace(std::move(acquired.value()));
  }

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
  if (dirty_prompt_include) {
    any_changed |= yaml::patchSectionInPlace(lines, {"system-prompt", "@deepseek-ai/dsh-system-prompt", {
        {"includeHarnessIdentity", cfg.include_harness_identity ? "true" : "false",
         cfg.include_harness_identity, false, true},
        {"includeRuntimeContext", cfg.include_runtime_context ? "true" : "false",
         cfg.include_runtime_context, false, true},
    }});
  }
  if (dirty_agent_team) {
    any_changed |= yaml::patchSectionInPlace(lines, {"agent-team", "@deepseek-ai/dsh-agent-team", {
        {"defaultEnabled", cfg.agent_team_default_enabled ? "true" : "false",
         !cfg.agent_team_default_enabled, false, true},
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
    // 设置页仅改写易失字段 selectedDefault 与传统模式开关，避免修改 default 触发配置重载
    std::vector<yaml::SyncKv> preset_entries;
    const bool selected_changed = (cfg.selected_agent_preset != baseline.selected_agent_preset ||
                                   cfg.default_agent_preset != baseline.default_agent_preset);
    if (selected_changed) {
      // 用户显式选择始终落盘（即使等于 ptc）；与上游 settings-store 保持一致
      const std::string selected = cfg.selected_agent_preset.value_or(cfg.default_agent_preset);
      preset_entries.push_back({"selectedDefault", selected, false, false, false});
    }
    // 显式选择写入该开关，标记为新格式配置并停止旧默认迁移
    preset_entries.push_back(
        {"legacyEnabled", cfg.legacy_enabled.value_or(false) ? "true" : "false", false, false, false});
    any_changed |= yaml::patchSectionInPlace(
        lines, {"agent-preset-registry", "@deepseek-ai/dsh-agent-preset-registry", std::move(preset_entries)});
  }
  if (dirty_chat && cfg.chat_enabled.has_value()) {
    // 聊天模式开关：显式关闭后不再自动启用
    any_changed |= yaml::patchSectionInPlace(
        lines, {"ui-agent-preset", "@deepseek-ai/dsh-client-ui-agent-preset", {
            {"chatEnabled", *cfg.chat_enabled ? "true" : "false", false, false, false},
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
    {
      // 内部布尔写 true/false；显式 null、或用户移除 baseline 中已有的布尔覆盖时删除 YAML 键；缺键且无覆盖不写
      const auto* base_st = findPluginState(baseline, "subagent");
      const bool baseline_has_allow_parent =
          base_st && base_st->config.is_object() && base_st->config.contains("allow_parent_model") &&
          base_st->config["allow_parent_model"].is_boolean();
      yaml::SyncKv parent_kv;
      parent_kv.key = "allowParentModel";
      if (pc.contains("allow_parent_model") && pc["allow_parent_model"].is_boolean()) {
        parent_kv.value = pc["allow_parent_model"].get<bool>() ? "true" : "false";
        parent_kv.raw_literal = true;
        parent_kv.is_default = false;
        parent_kv.remove_when_default = false;
      } else if ((pc.contains("allow_parent_model") && pc["allow_parent_model"].is_null()) ||
                 baseline_has_allow_parent) {
        parent_kv.is_default = true;
        parent_kv.remove_when_default = true;
      }
      if (!parent_kv.value.empty() || parent_kv.remove_when_default) {
        any_changed |= yaml::patchSectionInPlace(lines,
                                                  {"subagent-model-selection-settings",
                                                   "@deepseek-ai/dsh-tool-subagent/model-selection-settings",
                                                   {parent_kv}});
      }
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

  if (dirty_auxiliary) {
    // 辅助模型共享行与任务行：仅回写变更行；恢复默认时删除对应键，空段由 YAML 助手清理。
    auto appendChoiceBlock = [](std::vector<std::string>& out, const AuxiliaryModelChoice& choice) {
      if (choice.kind == AuxiliaryModelChoiceKind::Exact) {
        out.push_back("    model:");
        out.push_back("      provider: " + yaml::formatScalar(choice.provider));
        out.push_back("      model: " + yaml::formatScalar(choice.model));
      }
    };
    auto appendReasoningEffort = [](std::vector<std::string>& out, const std::optional<std::string>& effort) {
      if (effort.has_value()) out.push_back("    reasoningEffort: " + yaml::formatScalar(*effort));
    };
    if (cfg.auxiliary_model != baseline.auxiliary_model) {
      const auto& shared = cfg.auxiliary_model;
      std::vector<std::string> model_blk;
      if (shared.model.kind == AuxiliaryModelChoiceKind::Exact) appendChoiceBlock(model_blk, shared.model);
      any_changed |= yaml::patchConfigSubBlock(lines, "auxiliary-model", "@deepseek-ai/dsh-auxiliary-model",
                                               "model", model_blk);
      std::vector<std::string> effort_blk;
      appendReasoningEffort(effort_blk, shared.reasoning_effort);
      any_changed |= yaml::patchConfigSubBlock(lines, "auxiliary-model", "@deepseek-ai/dsh-auxiliary-model",
                                               "reasoningEffort", effort_blk);
      std::vector<std::string> candidates_blk;
      if (shared.candidates_configured) {
        if (shared.candidates.empty()) {
          candidates_blk.push_back("    candidates: []");
        } else {
          candidates_blk.push_back("    candidates:");
          for (const auto& c : shared.candidates) {
            candidates_blk.push_back("      - provider: " + yaml::formatScalar(c.provider));
            candidates_blk.push_back("        model: " + yaml::formatScalar(c.model));
          }
        }
      }
      any_changed |= yaml::patchConfigSubBlock(lines, "auxiliary-model", "@deepseek-ai/dsh-auxiliary-model",
                                               "candidates", candidates_blk);
    }
    std::vector<std::string> task_ids;
    for (const auto& [id, _] : cfg.auxiliary_tasks) task_ids.push_back(id);
    for (const auto& [id, _] : baseline.auxiliary_tasks) {
      if (std::find(task_ids.begin(), task_ids.end(), id) == task_ids.end()) task_ids.push_back(id);
    }
    for (const auto& id : task_ids) {
      const auto cit = cfg.auxiliary_tasks.find(id);
      const auto bit = baseline.auxiliary_tasks.find(id);
      const AuxiliaryModelTaskConfig* next = cit == cfg.auxiliary_tasks.end() ? nullptr : &cit->second;
      const AuxiliaryModelTaskConfig* prev = bit == baseline.auxiliary_tasks.end() ? nullptr : &bit->second;
      const AuxiliaryModelTaskConfig empty_task;
      const AuxiliaryModelTaskConfig& a = next ? *next : empty_task;
      const AuxiliaryModelTaskConfig& b = prev ? *prev : empty_task;
      if (a == b) continue;
      const std::string row_id = "auxiliary-model-" + id;
      std::vector<std::string> model_blk;
      if (a.model.kind == AuxiliaryModelChoiceKind::Primary) {
        model_blk.push_back("    model: primary");
      } else if (a.model.kind == AuxiliaryModelChoiceKind::Auxiliary) {
        model_blk.push_back("    model: auxiliary");
      } else if (a.model.kind == AuxiliaryModelChoiceKind::Exact) {
        appendChoiceBlock(model_blk, a.model);
      }
      any_changed |= yaml::patchConfigSubBlock(lines, row_id, "@deepseek-ai/dsh-auxiliary-model/slot",
                                               "model", model_blk);
      std::vector<std::string> effort_blk;
      appendReasoningEffort(effort_blk, a.reasoning_effort);
      any_changed |= yaml::patchConfigSubBlock(lines, row_id, "@deepseek-ai/dsh-auxiliary-model/slot",
                                               "reasoningEffort", effort_blk);
    }
  }

  if (dirty_compaction) {
    const auto& cb = cfg.compaction_basic;
    auto kv = [](const char* key, bool has, std::string value, bool literal = true) -> yaml::SyncKv {
      return {key, has ? std::move(value) : std::string{}, !has, literal, true};
    };
    std::vector<std::string> limits_blk;
    if (cb.summary_tool_result_limits &&
        (cb.summary_tool_result_limits->threshold_chars || cb.summary_tool_result_limits->head_chars ||
         cb.summary_tool_result_limits->tail_chars)) {
      const auto& l = *cb.summary_tool_result_limits;
      limits_blk.push_back("    summaryToolResultLimits:");
      if (l.threshold_chars) limits_blk.push_back("      thresholdChars: " + std::to_string(*l.threshold_chars));
      if (l.head_chars) limits_blk.push_back("      headChars: " + std::to_string(*l.head_chars));
      if (l.tail_chars) limits_blk.push_back("      tailChars: " + std::to_string(*l.tail_chars));
    }
    any_changed |= yaml::patchConfigSubBlock(lines, "compaction-basic", "@deepseek-ai/dsh-compaction-basic",
                                             "summaryToolResultLimits", limits_blk);
    auto appendPolicyLines = [&](std::vector<std::string>& out, const CompactionPolicyConfig& p) {
      if (p.threshold_ratio) out.push_back("        thresholdRatio: " + yaml::formatDoubleClean(*p.threshold_ratio));
      if (p.headroom_tokens) out.push_back("        headroomTokens: " + std::to_string(*p.headroom_tokens));
      if (p.retain_tail) out.push_back(std::string("        retainTail: ") + (*p.retain_tail ? "true" : "false"));
      if (p.retain_ratio) out.push_back("        retainRatio: " + yaml::formatDoubleClean(*p.retain_ratio));
      if (p.retain_tokens) out.push_back("        retainTokens: " + std::to_string(*p.retain_tokens));
      if (p.quote_ratio) out.push_back("        quoteRatio: " + yaml::formatDoubleClean(*p.quote_ratio));
      if (p.quote_tokens) out.push_back("        quoteTokens: " + std::to_string(*p.quote_tokens));
      if (p.quote_before_summary) out.push_back(std::string("        quoteBeforeSummary: ") + (*p.quote_before_summary ? "true" : "false"));
      if (p.include_failed_tool_calls) out.push_back(std::string("        includeFailedToolCalls: ") + (*p.include_failed_tool_calls ? "true" : "false"));
      if (p.summarization_provider) out.push_back("        summarizationProvider: " + yaml::formatScalar(*p.summarization_provider));
      if (p.summarization_model) out.push_back("        summarizationModel: " + yaml::formatScalar(*p.summarization_model));
      if (p.max_tokens) out.push_back("        maxTokens: " + std::to_string(*p.max_tokens));
      if (p.min_summary_tokens) out.push_back("        minSummaryTokens: " + std::to_string(*p.min_summary_tokens));
      if (p.max_summary_omissions) out.push_back("        maxSummaryOmissions: " + std::to_string(*p.max_summary_omissions));
      if (p.max_pressure_failures) out.push_back("        maxPressureFailures: " + std::to_string(*p.max_pressure_failures));
      if (p.max_overflow_retries) out.push_back("        maxOverflowRetries: " + std::to_string(*p.max_overflow_retries));
      if (p.summary_tool_result_limits &&
          (p.summary_tool_result_limits->threshold_chars || p.summary_tool_result_limits->head_chars ||
           p.summary_tool_result_limits->tail_chars)) {
        const auto& l = *p.summary_tool_result_limits;
        out.push_back("        summaryToolResultLimits:");
        if (l.threshold_chars) out.push_back("          thresholdChars: " + std::to_string(*l.threshold_chars));
        if (l.head_chars) out.push_back("          headChars: " + std::to_string(*l.head_chars));
        if (l.tail_chars) out.push_back("          tailChars: " + std::to_string(*l.tail_chars));
      }
    };
    std::vector<std::string> policies_blk;
    if (!cb.model_policies.empty()) {
      policies_blk.push_back("    modelPolicies:");
      for (const auto& p : cb.model_policies) {
        policies_blk.push_back("      - provider: " + yaml::formatScalar(p.provider));
        policies_blk.push_back("        model: " + yaml::formatScalar(p.model));
        appendPolicyLines(policies_blk, p);
      }
    }
    any_changed |= yaml::patchConfigSubBlock(lines, "compaction-basic", "@deepseek-ai/dsh-compaction-basic",
                                             "modelPolicies", policies_blk);
    std::vector<yaml::SyncKv> entries;
  entries.push_back(kv("thresholdRatio", cb.threshold_ratio.has_value(), cb.threshold_ratio ? yaml::formatDoubleClean(*cb.threshold_ratio) : ""));
  entries.push_back(kv("headroomTokens", cb.headroom_tokens.has_value(), cb.headroom_tokens ? std::to_string(*cb.headroom_tokens) : ""));
  entries.push_back(kv("retainTail", cb.retain_tail.has_value(), cb.retain_tail ? (*cb.retain_tail ? "true" : "false") : ""));
  entries.push_back(kv("retainRatio", cb.retain_ratio.has_value(), cb.retain_ratio ? yaml::formatDoubleClean(*cb.retain_ratio) : ""));
  entries.push_back(kv("retainTokens", cb.retain_tokens.has_value(), cb.retain_tokens ? std::to_string(*cb.retain_tokens) : ""));
  entries.push_back(kv("quoteRatio", cb.quote_ratio.has_value(), cb.quote_ratio ? yaml::formatDoubleClean(*cb.quote_ratio) : ""));
  entries.push_back(kv("quoteTokens", cb.quote_tokens.has_value(), cb.quote_tokens ? std::to_string(*cb.quote_tokens) : ""));
  entries.push_back(kv("quoteBeforeSummary", cb.quote_before_summary.has_value(), cb.quote_before_summary ? (*cb.quote_before_summary ? "true" : "false") : ""));
  entries.push_back(kv("includeFailedToolCalls", cb.include_failed_tool_calls.has_value(), cb.include_failed_tool_calls ? (*cb.include_failed_tool_calls ? "true" : "false") : ""));
  entries.push_back(kv("summarizationProvider", cb.summarization_provider.has_value(), cb.summarization_provider ? *cb.summarization_provider : "", false));
  entries.push_back(kv("summarizationModel", cb.summarization_model.has_value(), cb.summarization_model ? *cb.summarization_model : "", false));
  entries.push_back(kv("maxTokens", cb.max_tokens.has_value(), cb.max_tokens ? std::to_string(*cb.max_tokens) : ""));
  entries.push_back(kv("minSummaryTokens", cb.min_summary_tokens.has_value(), cb.min_summary_tokens ? std::to_string(*cb.min_summary_tokens) : ""));
  entries.push_back(kv("maxSummaryOmissions", cb.max_summary_omissions.has_value(), cb.max_summary_omissions ? std::to_string(*cb.max_summary_omissions) : ""));
  entries.push_back(kv("maxPressureFailures", cb.max_pressure_failures.has_value(), cb.max_pressure_failures ? std::to_string(*cb.max_pressure_failures) : ""));
  entries.push_back(kv("maxOverflowRetries", cb.max_overflow_retries.has_value(), cb.max_overflow_retries ? std::to_string(*cb.max_overflow_retries) : ""));
    entries.push_back(kv("auto", cb.auto_enabled.has_value(), cb.auto_enabled ? (*cb.auto_enabled ? "true" : "false") : ""));
    any_changed |= yaml::patchSectionInPlace(lines, {"compaction-basic", "@deepseek-ai/dsh-compaction-basic", std::move(entries)});
  }

  if (dirty_cot) {
    const auto* st = findPluginState(cfg, "cot-translation");
    const nlohmann::json pc = (st && st->config.is_object()) ? st->config : nlohmann::json::object();
    const std::string prov = jsonStrOr(pc, "provider");
    std::string lang = jsonStrOr(pc, "target_language");
    if (lang == "zh-CN") lang = "zh";
    const auto readInt = [&pc](const char* key, int64_t fallback) {
      const auto it = pc.find(key);
      return it != pc.end() && it->is_number_integer() ? it->get<int64_t>() : fallback;
    };
    const int64_t llmTimeoutMs = std::clamp<int64_t>(readInt("llm_timeout_ms", 60'000), 1, 2'147'483'647);
    const int64_t llmMaxOutputTokens = std::clamp<int64_t>(readInt("llm_max_output_tokens", 8192), 1, 1'048'576);
    any_changed |= yaml::patchSectionInPlace(lines, {
        "cot-translation",
        "@deepseek-ai/dsh-experimental-client-ui-cot-translation",
        {
            {"provider", prov, prov.empty() || prov == "bing", false, true},
            {"targetLanguage", lang, lang.empty() || lang == "auto", false, true},
            {"llmTimeoutMs", std::to_string(llmTimeoutMs), llmTimeoutMs == 60'000, false, true},
            {"llmMaxOutputTokens", std::to_string(llmMaxOutputTokens), llmMaxOutputTokens == 8192, false, true},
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
        {"blockSystemInput", cua_block_input ? "true" : "false", !cua_block_input, true, true},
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
        {"blockSystemInput", cua_block_input ? "true" : "false", !cua_block_input, true, true},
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
    entries.push_back({"progressiveDisclosure", cua_progressive_disclosure ? "true" : "false",
                       cua_progressive_disclosure, true, true});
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
    if (cua_agent_preset.has_value()) {
      yaml::SyncKv agent_kv;
      agent_kv.key = "agentPreset";
      if (cua_agent_preset->is_string()) {
        agent_kv.value = cua_agent_preset->get<std::string>();
        agent_kv.raw_literal = false;
        agent_kv.is_default = false;
        agent_kv.remove_when_default = false;
      } else {
        agent_kv.value = "false";
        agent_kv.raw_literal = true;
        agent_kv.is_default = false;
        agent_kv.remove_when_default = true;
      }
      entries.push_back(std::move(agent_kv));
    }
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

    // 嵌套块与 screenshotTarget 由详情页直接编辑，缺失即删除覆盖块以回到默认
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
